#include "level/terrain.h"

#include <algorithm>
#include <array>
#include <optional>
#include <map>
#include <unordered_map>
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

namespace {

bool powerOfTwo(uint32_t v) { return v && !(v & (v - 1)); }

// Martini (mapbox/martini): RTIN errors over a grid of n + 1 samples a side
// (n a power of two). errors[i] is the largest height error the surface has
// when the triangle whose hypotenuse midpoint is sample i is not split, its
// descendants' included, so a split decision implies its parents'.
std::vector<float> rtinErrors(uint32_t n, const std::vector<float> &h) {
  const uint32_t size = n + 1;
  std::vector<float> errors(size_t(size) * size, 0.0f);
  const uint64_t triangles = uint64_t(n) * n * 2 - 2, parents = triangles - uint64_t(n) * n;
  for (uint64_t i = triangles; i-- > 0;) {
    uint64_t id = i + 2;
    uint32_t ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;
    if (id & 1)
      bx = by = cx = n;
    else
      ax = ay = cy = n;
    while ((id >>= 1) > 1) {
      const uint32_t mx = (ax + bx) >> 1, my = (ay + by) >> 1;
      if (id & 1) {
        bx = ax, by = ay, ax = cx, ay = cy;
      } else {
        ax = bx, ay = by, bx = cx, by = cy;
      }
      cx = mx, cy = my;
    }
    const uint32_t mx = (ax + bx) >> 1, my = (ay + by) >> 1;
    const size_t middle = size_t(my) * size + mx;
    const float interpolated = (h[size_t(ay) * size + ax] + h[size_t(by) * size + bx]) * 0.5f;
    float e = std::max(errors[middle], std::abs(interpolated - h[middle]));
    if (i < parents) {
      const uint32_t qx = mx + my - ay, qy = my + ax - mx; // the right angle's vertex
      e = std::max({e, errors[size_t((ay + qy) >> 1) * size + ((ax + qx) >> 1)],
                    errors[size_t((by + qy) >> 1) * size + ((bx + qx) >> 1)]});
    }
    errors[middle] = e;
  }
  return errors;
}

uint64_t layerBit(uint8_t layer) { return layer < 64 ? 1ull << layer : 0; }
unsigned lowestBit(uint64_t bits) { return unsigned(__builtin_ctzll(bits)); } // bits != 0

// The layers of the samples in a rectangle, as bits (layers 0..63): exact
// for small rectangles, else from an OR pyramid (a superset, a block of the
// rectangle's size around it).
class LayerMasks {
public:
  explicit LayerMasks(std::vector<uint64_t> level0, uint32_t size) {
    m_levels.push_back(std::move(level0));
    m_sizes.push_back(size);
    while (m_sizes.back() > 1) {
      const uint32_t from = m_sizes.back(), to = (from + 1) / 2;
      std::vector<uint64_t> next(size_t(to) * to, 0);
      const auto &prev = m_levels.back();
      for (uint32_t y = 0; y < from; ++y)
        for (uint32_t x = 0; x < from; ++x)
          next[size_t(y / 2) * to + x / 2] |= prev[size_t(y) * from + x];
      m_levels.push_back(std::move(next));
      m_sizes.push_back(to);
    }
  }
  uint64_t query(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) const {
    uint32_t level = 0;
    if (uint64_t(x1 - x0 + 1) * (y1 - y0 + 1) > 1024)
      while ((1u << level) < std::max(x1 - x0 + 1, y1 - y0 + 1))
        ++level;
    const auto &data = m_levels[level];
    const uint32_t size = m_sizes[level];
    uint64_t bits = 0;
    for (uint32_t y = y0 >> level; y <= (y1 >> level) && y < size; ++y)
      for (uint32_t x = x0 >> level; x <= (x1 >> level) && x < size; ++x)
        bits |= data[size_t(y) * size + x];
    return bits;
  }

private:
  std::vector<std::vector<uint64_t>> m_levels;
  std::vector<uint32_t> m_sizes;
};

} // namespace

bool layerCoverage(const HeightField &f, uint32_t x, uint32_t y, uint8_t layer) {
  const uint32_t s = f.size;
  const uint8_t own = f.layers[size_t(y) * s + x];
  if (own == 255 || own < layer)
    return false;
  if (own == layer)
    return true;
  for (int dy = -1; dy <= 1; ++dy)
    for (int dx = -1; dx <= 1; ++dx) {
      const int64_t nx = int64_t(x) + dx, ny = int64_t(y) + dy;
      if (nx >= 0 && ny >= 0 && nx < s && ny < s && f.layers[size_t(ny) * s + size_t(nx)] == layer)
        return true;
    }
  return false;
}

std::vector<Chunk> build(const HeightField &f, const scene::Terrain &t, uint32_t quads, uint32_t step,
                         float maxError, bool blend) {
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
  auto layerAt = [&](int64_t x, int64_t y) {
    return f.layers[size_t(std::clamp<int64_t>(y, 0, s - 1) * s + std::clamp<int64_t>(x, 0, s - 1))];
  };
  const float d = float(step);
  auto vertexAt = [&](int64_t sx, int64_t sy) {
    mesh::Vertex v{};
    v.position[0] = t.position[0] + float(sx) * t.squareSize;
    v.position[1] = t.position[1] + float(sy) * t.squareSize;
    v.position[2] = t.position[2] + height(sx, sy);
    // Central differences (over the samples kept).
    const float dx = (height(sx + step, sy) - height(sx - step, sy)) / (2 * d * t.squareSize);
    const float dy = (height(sx, sy + step) - height(sx, sy - step)) / (2 * d * t.squareSize);
    const float len = std::sqrt(dx * dx + dy * dy + 1);
    v.normal[0] = -dx / len;
    v.normal[1] = -dy / len;
    v.normal[2] = 1 / len;
    // Metres from the terrain's corner (u along +x, v along +y, as BeamNG's
    // terrain coordinates run). The material's texture size scales them later.
    v.uv[0] = float(sx) * t.squareSize;
    v.uv[1] = float(sy) * t.squareSize;
    return v;
  };
  auto layerName = [&](uint8_t layer) -> std::string {
    if (layer < f.materials.size())
      return f.materials[layer];
    if (layer < t.materials.size())
      return t.materials[layer];
    return {};
  };
  // Blending: each sample's layer, and the layers whose coverage is above
  // zero there (layerCoverage: its own, and those below it among the 3 x 3
  // samples around it).
  std::optional<LayerMasks> ownMasks, coverMasks;
  if (blend) {
    std::vector<uint64_t> own(size_t(s) * s), cover(size_t(s) * s, 0);
    for (size_t i = 0; i < own.size(); ++i)
      own[i] = layerBit(f.layers[i]);
    for (uint32_t y = 0; y < s; ++y)
      for (uint32_t x = 0; x < s; ++x) {
        const uint64_t self = own[size_t(y) * s + x];
        uint64_t bits = 0;
        for (uint32_t ny = y ? y - 1 : 0; ny <= std::min(y + 1, s - 1); ++ny)
          for (uint32_t nx = x ? x - 1 : 0; nx <= std::min(x + 1, s - 1); ++nx)
            bits |= own[size_t(ny) * s + nx];
        cover[size_t(y) * s + x] = self ? self | (bits & (self - 1)) : 0;
      }
    ownMasks.emplace(std::move(own), s);
    coverMasks.emplace(std::move(cover), s);
  }
  // Each chunk's triangles (sample coordinates, counter-clockwise from +Z)
  // become a surface per layer: a triangle takes the layer most of its
  // corners and its centre have (ties: the centre's); over a hole (layer
  // 255) it is left out. Blending: the lowest layer it spans instead, and a
  // sheet for each layer above that one near it.
  using Corner = std::array<uint32_t, 2>;
  using Slots = std::pair<mesh::Surface, std::unordered_map<uint64_t, uint32_t>>;
  auto assemble = [&](const std::vector<Corner> &corners) {
    Chunk chunk;
    std::map<uint8_t, Slots> byLayer, overlays;
    auto add = [&](Slots &target, const Corner &a, const Corner &b, const Corner &c) {
      auto &[surf, slots] = target;
      for (const Corner *corner : {&a, &b, &c}) {
        const uint64_t key = uint64_t((*corner)[1]) << 32 | (*corner)[0];
        auto [it, added] = slots.try_emplace(key, uint32_t(surf.vertices.size()));
        if (added)
          surf.vertices.push_back(vertexAt((*corner)[0], (*corner)[1]));
        surf.indices.push_back(it->second);
      }
    };
    for (size_t i = 0; i + 2 < corners.size(); i += 3) {
      const Corner &a = corners[i], &b = corners[i + 1], &c = corners[i + 2];
      const uint8_t centre = layerAt((int64_t(a[0]) + b[0] + c[0]) / 3, (int64_t(a[1]) + b[1] + c[1]) / 3);
      const uint8_t votes[3] = {layerAt(a[0], a[1]), layerAt(b[0], b[1]), layerAt(c[0], c[1])};
      uint8_t layer = centre;
      for (int k = 0; k < 3; ++k)
        if (votes[k] != centre && std::count(votes, votes + 3, votes[k]) >= 2)
          layer = votes[k];
      if (layer == 255)
        continue;
      if (blend) {
        const uint32_t x0 = std::min({a[0], b[0], c[0]}), y0 = std::min({a[1], b[1], c[1]});
        const uint32_t x1 = std::min(std::max({a[0], b[0], c[0]}), s - 1);
        const uint32_t y1 = std::min(std::max({a[1], b[1], c[1]}), s - 1);
        if (const uint64_t own = ownMasks->query(x0, y0, x1, y1)) {
          const unsigned base = unsigned(lowestBit(own));
          layer = uint8_t(base);
          uint64_t above = base < 63 ? coverMasks->query(x0, y0, x1, y1) & ~((2ull << base) - 1) : 0;
          for (; above; above &= above - 1)
            add(overlays[uint8_t(lowestBit(above))], a, b, c);
        }
      }
      add(byLayer[layer], a, b, c);
    }
    for (auto &[layer, entry] : byLayer) {
      entry.first.material = layerName(layer);
      chunk.surfaces.push_back(std::move(entry.first));
    }
    for (auto &[layer, entry] : overlays) {
      entry.first.material = layerName(layer);
      chunk.overlays.push_back(std::move(entry.first));
    }
    return chunk;
  };
  // Simplified: the grid has n cells a side (s = n samples: the far row is
  // the last one again, as the full-resolution path's clamp has it).
  const uint32_t n = powerOfTwo(s) ? s : powerOfTwo(s - 1) ? s - 1 : 0;
  if (maxError > 0 && step == 1 && n >= quads && powerOfTwo(quads)) {
    const uint32_t size = n + 1;
    std::vector<float> h(size_t(size) * size);
    for (uint32_t y = 0; y < size; ++y)
      for (uint32_t x = 0; x < size; ++x)
        h[size_t(y) * size + x] = height(x, y);
    const std::vector<float> errors = rtinErrors(n, h);
    const uint32_t perSide = n / quads;
    std::vector<std::vector<Corner>> corners(size_t(perSide) * perSide);
    // Split while the triangle is larger than a chunk or its error exceeds
    // maxError: both are the same for the triangles on either side of a
    // hypotenuse, so neighbours split together and no edge is left T-joined.
    struct Item {
      uint32_t ax, ay, bx, by, cx, cy;
    };
    std::vector<Item> stack{{0, 0, n, n, n, 0}, {n, n, 0, 0, 0, n}};
    while (!stack.empty()) {
      const Item tri = stack.back();
      stack.pop_back();
      const uint32_t mx = (tri.ax + tri.bx) >> 1, my = (tri.ay + tri.by) >> 1;
      const uint32_t low[2] = {std::min({tri.ax, tri.bx, tri.cx}), std::min({tri.ay, tri.by, tri.cy})};
      const uint32_t high[2] = {std::max({tri.ax, tri.bx, tri.cx}), std::max({tri.ay, tri.by, tri.cy})};
      const bool leaf = (tri.ax > tri.cx ? tri.ax - tri.cx : tri.cx - tri.ax) +
                            (tri.ay > tri.cy ? tri.ay - tri.cy : tri.cy - tri.ay) <=
                        1;
      if (!leaf && (high[0] - low[0] > quads || high[1] - low[1] > quads ||
                    errors[size_t(my) * size + mx] > maxError)) {
        stack.push_back({tri.cx, tri.cy, tri.ax, tri.ay, mx, my});
        stack.push_back({tri.bx, tri.by, tri.cx, tri.cy, mx, my});
        continue;
      }
      const uint32_t chunkX = std::min((low[0] + high[0]) / 2 / quads, perSide - 1);
      const uint32_t chunkY = std::min((low[1] + high[1]) / 2 / quads, perSide - 1);
      auto &list = corners[size_t(chunkY) * perSide + chunkX];
      const int64_t cross = (int64_t(tri.bx) - tri.ax) * (int64_t(tri.cy) - tri.ay) -
                            (int64_t(tri.by) - tri.ay) * (int64_t(tri.cx) - tri.ax);
      const Corner a{tri.ax, tri.ay}, b{tri.bx, tri.by}, c{tri.cx, tri.cy};
      if (cross > 0)
        list.insert(list.end(), {a, b, c});
      else
        list.insert(list.end(), {a, c, b});
    }
    for (const auto &list : corners)
      chunks.push_back(assemble(list));
    return chunks;
  }
  // Every `step`th sample. Cells per side (the last sample row is the far edge).
  const uint32_t cells = (s - 1) / step;
  std::vector<Corner> list;
  for (uint32_t cy = 0; cy < cells; cy += quads) {
    for (uint32_t cx = 0; cx < cells; cx += quads) {
      const uint32_t w = std::min(quads, cells - cx), h = std::min(quads, cells - cy);
      list.clear();
      for (uint32_t j = 0; j < h; ++j) {
        for (uint32_t i = 0; i < w; ++i) {
          const uint32_t x0 = (cx + i) * step, y0 = (cy + j) * step, x1 = x0 + step, y1 = y0 + step;
          list.insert(list.end(), {Corner{x0, y0}, Corner{x1, y0}, Corner{x1, y1}, Corner{x0, y0}, Corner{x1, y1},
                                   Corner{x0, y1}});
        }
      }
      chunks.push_back(assemble(list));
    }
  }
  return chunks;
}

} // namespace beampt::terrain
