#include "host/texture_bake.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace beampt::bake {
namespace {

float toLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
float toSrgb(float v) {
  v = std::clamp(v, 0.0f, 1.0f);
  return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
}

struct LinearTable {
  float values[256];
  LinearTable() {
    for (int i = 0; i < 256; ++i)
      values[i] = toLinear(i / 255.0f);
  }
};
const LinearTable &linearTable() {
  static const LinearTable table;
  return table;
}

uint16_t pack565(const float c[3]) {
  const int r = std::clamp(int(std::lround(c[0] * 31 / 255)), 0, 31);
  const int g = std::clamp(int(std::lround(c[1] * 63 / 255)), 0, 63);
  const int b = std::clamp(int(std::lround(c[2] * 31 / 255)), 0, 31);
  return uint16_t(r << 11 | g << 5 | b);
}
void unpack565(uint16_t v, int out[3]) {
  const int r = v >> 11 & 31, g = v >> 5 & 63, b = v & 31;
  out[0] = r << 3 | r >> 2;
  out[1] = g << 2 | g >> 4;
  out[2] = b << 3 | b >> 2;
}

// A 4 x 4 block's colours: endpoints along the principal axis of its
// colours (inset a sixteenth), each texel the nearest of the four.
void colorBlock(const uint8_t px[16][4], uint8_t out[8]) {
  float mean[3] = {};
  for (int i = 0; i < 16; ++i)
    for (int c = 0; c < 3; ++c)
      mean[c] += px[i][c] / 16.0f;
  float cov[6] = {};
  for (int i = 0; i < 16; ++i) {
    const float d[3] = {px[i][0] - mean[0], px[i][1] - mean[1], px[i][2] - mean[2]};
    cov[0] += d[0] * d[0];
    cov[1] += d[0] * d[1];
    cov[2] += d[0] * d[2];
    cov[3] += d[1] * d[1];
    cov[4] += d[1] * d[2];
    cov[5] += d[2] * d[2];
  }
  float axis[3] = {1, 1, 1};
  for (int iteration = 0; iteration < 6; ++iteration) {
    const float next[3] = {cov[0] * axis[0] + cov[1] * axis[1] + cov[2] * axis[2],
                           cov[1] * axis[0] + cov[3] * axis[1] + cov[4] * axis[2],
                           cov[2] * axis[0] + cov[4] * axis[1] + cov[5] * axis[2]};
    const float len = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2]);
    if (len < 1e-6f)
      break;
    for (int c = 0; c < 3; ++c)
      axis[c] = next[c] / len;
  }
  float low = 1e9f, high = -1e9f;
  for (int i = 0; i < 16; ++i) {
    const float t = (px[i][0] - mean[0]) * axis[0] + (px[i][1] - mean[1]) * axis[1] + (px[i][2] - mean[2]) * axis[2];
    low = std::min(low, t);
    high = std::max(high, t);
  }
  const float inset = (high - low) / 16;
  low += inset;
  high -= inset;
  float e0[3], e1[3];
  for (int c = 0; c < 3; ++c) {
    e0[c] = std::clamp(mean[c] + axis[c] * high, 0.0f, 255.0f);
    e1[c] = std::clamp(mean[c] + axis[c] * low, 0.0f, 255.0f);
  }
  uint16_t c0 = pack565(e0), c1 = pack565(e1);
  if (c0 < c1)
    std::swap(c0, c1);
  int palette[4][3];
  unpack565(c0, palette[0]);
  unpack565(c1, palette[1]);
  for (int c = 0; c < 3; ++c) {
    palette[2][c] = (2 * palette[0][c] + palette[1][c]) / 3;
    palette[3][c] = (palette[0][c] + 2 * palette[1][c]) / 3;
  }
  uint32_t indices = 0;
  if (c0 != c1)
    for (int i = 0; i < 16; ++i) {
      int best = 0, bestDistance = 1 << 30;
      for (int k = 0; k < 4; ++k) {
        int distance = 0;
        for (int c = 0; c < 3; ++c)
          distance += (px[i][c] - palette[k][c]) * (px[i][c] - palette[k][c]);
        if (distance < bestDistance) {
          bestDistance = distance;
          best = k;
        }
      }
      indices |= uint32_t(best) << (2 * i);
    }
  std::memcpy(out, &c0, 2);
  std::memcpy(out + 2, &c1, 2);
  std::memcpy(out + 4, &indices, 4);
}

// A 4 x 4 block's alpha (BC3's first half): its extremes as endpoints, eight
// values between.
void alphaBlock(const uint8_t px[16][4], uint8_t out[8]) {
  int a0 = 0, a1 = 255;
  for (int i = 0; i < 16; ++i) {
    a0 = std::max<int>(a0, px[i][3]);
    a1 = std::min<int>(a1, px[i][3]);
  }
  out[0] = uint8_t(a0);
  out[1] = uint8_t(a1);
  uint64_t indices = 0;
  if (a0 != a1) {
    int palette[8] = {a0, a1};
    for (int k = 1; k < 7; ++k)
      palette[k + 1] = ((7 - k) * a0 + k * a1) / 7;
    for (int i = 0; i < 16; ++i) {
      int best = 0, bestDistance = 1 << 30;
      for (int k = 0; k < 8; ++k) {
        const int distance = std::abs(px[i][3] - palette[k]);
        if (distance < bestDistance) {
          bestDistance = distance;
          best = k;
        }
      }
      indices |= uint64_t(best) << (3 * i);
    }
  }
  for (int b = 0; b < 6; ++b)
    out[2 + b] = uint8_t(indices >> (8 * b));
}

} // namespace

std::vector<Level> mipChain(Level level, bool srgb) {
  std::vector<Level> chain;
  chain.push_back(std::move(level));
  const auto &linear = linearTable().values;
  while (chain.back().width > 1 || chain.back().height > 1) {
    const Level &from = chain.back();
    Level to;
    to.width = std::max(1u, from.width / 2);
    to.height = std::max(1u, from.height / 2);
    to.data.resize(size_t(to.width) * to.height * 4);
    for (uint32_t y = 0; y < to.height; ++y)
      for (uint32_t x = 0; x < to.width; ++x) {
        const uint32_t xs[2] = {std::min(2 * x, from.width - 1), std::min(2 * x + 1, from.width - 1)};
        const uint32_t ys[2] = {std::min(2 * y, from.height - 1), std::min(2 * y + 1, from.height - 1)};
        float sum[4] = {};
        for (uint32_t yy : ys)
          for (uint32_t xx : xs) {
            const uint8_t *p = &from.data[(size_t(yy) * from.width + xx) * 4];
            for (int c = 0; c < 4; ++c)
              sum[c] += srgb && c < 3 ? linear[p[c]] : p[c] / 255.0f;
          }
        uint8_t *q = &to.data[(size_t(y) * to.width + x) * 4];
        for (int c = 0; c < 4; ++c) {
          const float v = sum[c] / 4;
          q[c] = uint8_t(std::lround(std::clamp(srgb && c < 3 ? toSrgb(v) : v, 0.0f, 1.0f) * 255));
        }
      }
    chain.push_back(std::move(to));
  }
  return chain;
}

void sampleBilinear(const Level &level, float u, float v, float out[4]) {
  const float x = u * level.width - 0.5f, y = v * level.height - 0.5f;
  const float fx = std::floor(x), fy = std::floor(y);
  const float wx = x - fx, wy = y - fy;
  auto wrap = [](int64_t i, uint32_t n) { return uint32_t(((i % int64_t(n)) + n) % n); };
  const uint32_t x0 = wrap(int64_t(fx), level.width), x1 = wrap(int64_t(fx) + 1, level.width);
  const uint32_t y0 = wrap(int64_t(fy), level.height), y1 = wrap(int64_t(fy) + 1, level.height);
  const uint8_t *p00 = &level.data[(size_t(y0) * level.width + x0) * 4];
  const uint8_t *p10 = &level.data[(size_t(y0) * level.width + x1) * 4];
  const uint8_t *p01 = &level.data[(size_t(y1) * level.width + x0) * 4];
  const uint8_t *p11 = &level.data[(size_t(y1) * level.width + x1) * 4];
  for (int c = 0; c < 4; ++c) {
    const float top = p00[c] + (p10[c] - p00[c]) * wx, bottom = p01[c] + (p11[c] - p01[c]) * wx;
    out[c] = (top + (bottom - top) * wy) / 255.0f;
  }
}

const Level &levelFor(const std::vector<Level> &chain, float texelsPerUnit, float wanted) {
  const float ratio = std::max(texelsPerUnit / std::max(wanted, 1e-6f), 1.0f);
  const size_t level = std::min(chain.size() - 1, size_t(std::lround(std::log2(ratio))));
  return chain[level];
}

materials::Image encode(const std::vector<Level> &levels, materials::Format format) {
  const bool bc3 = format == materials::Format::BC3 || format == materials::Format::BC3_SRGB;
  const size_t blockBytes = bc3 ? 16 : 8;
  materials::Image image;
  image.width = levels.front().width;
  image.height = levels.front().height;
  image.mips = uint32_t(levels.size());
  image.format = format;
  size_t total = 0;
  for (const Level &l : levels)
    total += size_t((l.width + 3) / 4) * ((l.height + 3) / 4) * blockBytes;
  image.data.resize(total);
  uint8_t *out = image.data.data();
  for (const Level &l : levels) {
    for (uint32_t by = 0; by < (l.height + 3) / 4; ++by)
      for (uint32_t bx = 0; bx < (l.width + 3) / 4; ++bx) {
        uint8_t px[16][4];
        for (uint32_t i = 0; i < 16; ++i) {
          const uint32_t x = std::min(bx * 4 + i % 4, l.width - 1), y = std::min(by * 4 + i / 4, l.height - 1);
          std::memcpy(px[i], &l.data[(size_t(y) * l.width + x) * 4], 4);
        }
        if (bc3) {
          alphaBlock(px, out);
          out += 8;
        }
        colorBlock(px, out);
        out += 8;
      }
  }
  return image;
}

materials::Image pack(const std::vector<Level> &levels, materials::Format format) {
  materials::Image image;
  image.width = levels.front().width;
  image.height = levels.front().height;
  image.mips = uint32_t(levels.size());
  image.format = format;
  for (const Level &l : levels)
    image.data.insert(image.data.end(), l.data.begin(), l.data.end());
  return image;
}

} // namespace beampt::bake
