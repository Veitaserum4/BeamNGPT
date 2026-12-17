#include "level/shore.h"

#include <algorithm>
#include <cmath>

namespace beampt::shore {
namespace {

// Sutherland-Hodgman against depth >= level (keepAbove) or depth <= level.
void clip(const std::vector<Vertex> &in, float level, bool keepAbove, std::vector<Vertex> &out) {
  out.clear();
  const size_t n = in.size();
  for (size_t i = 0; i < n; ++i) {
    const Vertex &a = in[i], &b = in[(i + 1) % n];
    const bool aIn = keepAbove ? a.depth >= level : a.depth <= level;
    const bool bIn = keepAbove ? b.depth >= level : b.depth <= level;
    if (aIn)
      out.push_back(a);
    if (aIn != bIn) {
      const float t = (level - a.depth) / (b.depth - a.depth);
      Vertex v;
      for (int k = 0; k < 3; ++k) {
        v.position[k] = a.position[k] + (b.position[k] - a.position[k]) * t;
        v.normal[k] = a.normal[k] + (b.normal[k] - a.normal[k]) * t;
      }
      v.depth = level;
      out.push_back(v);
    }
  }
}

} // namespace

void slice(const float tri[3][3], const float (*normals)[3], const Surface &surface, const std::vector<float> &levels, std::vector<Vertex> &out) {
  if (levels.size() < 2)
    return;
  std::vector<Vertex> corners(3);
  float lo = 1e30f, hi = -1e30f;
  for (int i = 0; i < 3; ++i) {
    float z;
    if (!surface(tri[i][0], tri[i][1], z))
      return;
    std::copy_n(tri[i], 3, corners[i].position);
    static const float up[3] = {0, 0, 1};
    std::copy_n(normals ? normals[i] : up, 3, corners[i].normal);
    corners[i].depth = z - tri[i][2];
    lo = std::min(lo, corners[i].depth);
    hi = std::max(hi, corners[i].depth);
  }
  if (hi < levels.front() || lo > levels.back())
    return;
  std::vector<Vertex> band, piece;
  for (size_t k = 0; k + 1 < levels.size(); ++k) {
    if (hi < levels[k] || lo > levels[k + 1])
      continue;
    clip(corners, levels[k], true, band);
    if (band.size() < 3)
      continue;
    clip(band, levels[k + 1], false, piece);
    for (size_t i = 1; i + 1 < piece.size(); ++i) {
      out.push_back(piece[0]);
      out.push_back(piece[i]);
      out.push_back(piece[i + 1]);
    }
  }
}

float foamAmount(float depth, float maxDepth) {
  if (maxDepth <= 0 || depth <= 0 || depth >= maxDepth)
    return 0;
  const float d = depth / maxDepth;
  float amount = 1 - d * d;
  // waterP.hlsl: "fade out the foam in very very low depth".
  if (amount > 0.8f)
    amount -= amount * (amount - 0.8f) / 0.2f;
  return std::max(amount, 0.0f);
}

float wetAmount(float depth, float wetDepth, float darkening, float band, float maxDepth) {
  if (depth <= -band || depth >= maxDepth)
    return 0;
  float amount = darkening * std::clamp((depth + band) / std::max(wetDepth + band, 1e-4f), 0.0f, 1.0f);
  const float fadeFrom = maxDepth * 0.75f;
  if (depth > fadeFrom)
    amount *= (maxDepth - depth) / (maxDepth - fadeFrom);
  return std::clamp(amount, 0.0f, 1.0f);
}

} // namespace beampt::shore
