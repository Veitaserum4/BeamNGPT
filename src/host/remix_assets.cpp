#include "host/remix_assets.h"
#include <cmath>
#include "host/log.h"
#include "host/texture_bake.h"

#include <remix/remix_native_ext.h>

// remixapi_MaterialDetailNormalEXT (OpenRemix branch detail-normal), for
// headers without it; runtimes without it skip the struct.
#ifndef REMIXAPI_STRUCT_TYPE_MATERIAL_DETAIL_NORMAL_EXT
#define REMIXAPI_STRUCT_TYPE_MATERIAL_DETAIL_NORMAL_EXT ((remixapi_StructType)0x7fff107d)
typedef struct remixapi_MaterialDetailNormalEXT {
  remixapi_StructType sType;
  const void *pNext;
  remixapi_Path texture;
  float repeatsPerUnit;
  float coatStrength, baseStrength;
} remixapi_MaterialDetailNormalEXT;
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwchar>

namespace beampt::assets {
namespace {

struct HashPath {
  wchar_t text[24];
  explicit HashPath(uint64_t h) { swprintf(text, 24, L"0x%llX", static_cast<unsigned long long>(h)); }
};

remixapi_Format remixFormat(materials::Format f) {
  switch (f) {
  case materials::Format::RGBA8: return REMIXAPI_FORMAT_R8G8B8A8_UNORM;
  case materials::Format::RGBA8_SRGB: return REMIXAPI_FORMAT_R8G8B8A8_SRGB;
  case materials::Format::BC1: return REMIXAPI_FORMAT_BC1_RGB_UNORM;
  case materials::Format::BC1_SRGB: return REMIXAPI_FORMAT_BC1_RGB_SRGB;
  case materials::Format::BC3: return REMIXAPI_FORMAT_BC3_UNORM;
  case materials::Format::BC3_SRGB: return REMIXAPI_FORMAT_BC3_SRGB;
  case materials::Format::BC5: return REMIXAPI_FORMAT_BC5_UNORM;
  case materials::Format::BC7: return REMIXAPI_FORMAT_BC7_UNORM;
  case materials::Format::BC7_SRGB: return REMIXAPI_FORMAT_BC7_SRGB;
  }
  return REMIXAPI_FORMAT_R8G8B8A8_UNORM;
}

} // namespace

uint64_t fnv(std::string_view s, uint64_t h) {
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

Preparer::Preparer(const vfs::FileSystem &fs, const materials::Library &library,
                   std::function<void(TextureData &&)> onTexture, std::function<void(MaterialData &&)> onMaterial,
                   const char *logTag)
    : m_fs(fs), m_library(library), m_onTexture(std::move(onTexture)), m_onMaterial(std::move(onMaterial)),
      m_tag(logTag) {}

uint64_t Preparer::texture(const std::string &path, bool srgb, const std::string &alphaFrom) {
  if (path.empty() || path[0] == '@') // "@DynamicTexture...": made by the game at run time
    return 0;
  const uint64_t hash = fnv(alphaFrom, fnv(path, srgb ? 0x5352474242ull : 0x4C494E));
  if (m_textures.count(hash))
    return hash;
  m_textures.insert(hash);
  std::vector<uint8_t> bytes;
  TextureData item;
  item.hash = hash;
  std::string err;
  if (!m_fs.read(path, bytes) || !materials::decode(bytes, path, srgb, item.image, &err)) {
    log("%s: texture %s: %s", m_tag, path.c_str(), err.empty() ? "missing" : err.c_str());
    return 0;
  }
  if (!alphaFrom.empty()) {
    std::vector<uint8_t> abytes;
    materials::Image alpha, color, alphaRgba;
    if (m_fs.read(alphaFrom, abytes) && materials::decode(abytes, alphaFrom, false, alpha, &err) &&
        materials::toRgba8(item.image, color) && materials::toRgba8(alpha, alphaRgba)) {
      materials::mergeAlpha(color, alphaRgba);
      item.image = std::move(color);
    }
  }
  m_onTexture(std::move(item));
  return hash;
}

namespace {

float srgbToLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
uint8_t linearToSrgb8(float v) {
  v = std::clamp(v, 0.0f, 1.0f);
  const float s = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
  return uint8_t(std::lround(s * 255));
}
uint8_t unorm8(float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); }

// BeamNG's strength of a macro or detail map at a distance from the camera
// (terrain.h.hlsl blendDetailMacro and calculateStrenth): [0] near fading to
// [1] far between distances[1] and [2], each attenuated by atten (1: to 0)
// before distances[1] and after distances[2]; 0 from `cutoff` on.
float strengthAt(const float strength[2], const float distances[4], const float atten[2], float distance,
                 float cutoff) {
  if (distance >= cutoff)
    return 0;
  auto ramp = [&](float from, float to) {
    return to > from ? std::clamp((distance - from) / (to - from), 0.0f, 1.0f) : distance > from ? 1.0f : 0.0f;
  };
  const float nearFactor = ramp(distances[0], distances[1]), middle = ramp(distances[1], distances[2]),
              farFactor = ramp(distances[2], distances[3]);
  const float a0 = 1 - atten[0], a1 = 1 - atten[1];
  const float nearValue = a0 * strength[0] + (strength[0] - a0 * strength[0]) * nearFactor;
  const float farValue = strength[1] + (a1 * strength[1] - strength[1]) * farFactor;
  return nearValue + (farValue - nearValue) * middle;
}

// The camera distance at which a texel of `metresPerTexel` covers about one
// pixel, as the path tracer picks the mip of a texture at that distance
// (BEAMPT_TERRAIN_FOOTPRINT radians a pixel). The tracer's footprint grows as
// 1 / cos of the view's angle to the ground, and ground seen from a car is
// seen at a grazing angle: at 15 degrees above it, 4 times as large, so a
// distance estimate from the pixel alone (65 degrees over 960 rows, 0.00118)
// faded the detail out 4 times too near (the sand at 10 m lost its ripples).
// The default allows for that angle: 0.00118 / 4.
float distanceForTexel(float metresPerTexel) {
  static const float footprint = [] {
    const char *v = std::getenv("BEAMPT_TERRAIN_FOOTPRINT");
    const float f = v ? float(std::atof(v)) : 0.0003f;
    return f > 0 ? f : 0.0003f;
  }();
  return metresPerTexel / footprint;
}

} // namespace

// BeamNG's terrain shader (shaders/common/terrain/terrain.h.hlsl,
// calculateValue) adds each map's macro and detail to its base map, by
// strengths that change with the distance from the camera, in stored values:
// colour = base + (macro x 2 - 1) x macroStrength + (detail x 2 - 1) x
// detailStrength; roughness likewise; the normal lerped toward the detail's.
// It blends up to four layers a pixel by the layer map (bilinear between its
// samples), sharpened by each layer's height. Remix multiplies a material's
// colour by one second texture (remixapi_MaterialColorModulationEXT), so a
// layer is made of:
//  - its mesh coordinates in its detail maps' repeats;
//  - a modulation covering the terrain once, a texel per sample: the base
//    colour map plus the macro's term (at a middle distance), stored as linear
//    x k so that it brightens as well as darkens (k per layer: its brightest
//    channel maps to 1); its alpha the layer's coverage (terrain::layerCoverage);
//  - its albedo lin(b + (detail x 2 - 1) x strength) / lin(b) / k per channel,
//    b the layer's mean colour: BeamNG's sum as a factor of the colour where
//    the layer is. The strength at the distance each mip is seen from (a texel
//    a pixel), so detail fades with distance as BeamNG fades it; roughness
//    and normal maps likewise, around the layer's mean base roughness and the
//    heightfield's normal;
//  - for its sheet over lower layers, a blend mask from its detail height:
//    BeamNG's height blend (calcHeightBlend) as smoothstep(g - r, g + r,
//    coverage), the centre g where the layer's height takes over.
// (Remix clamps albedo x tint to 1 before the modulation; neither texture
// exceeds it.)
std::vector<TerrainLayer> Preparer::terrainLayers(const terrain::HeightField &field, const scene::Terrain &t) {
  const std::vector<std::string> &names = field.materials.empty() ? t.materials : field.materials;
  std::vector<TerrainLayer> layers(names.size());
  const uint32_t s = field.size;
  if (!s || field.layers.size() < size_t(s) * s)
    return layers;
  // Decoded maps (stored values) and their mips, by path.
  std::unordered_map<std::string, std::vector<bake::Level>> chains;
  auto chain = [&](const std::string &path) -> const std::vector<bake::Level> * {
    if (path.empty() || path[0] == '@')
      return nullptr;
    auto [it, added] = chains.try_emplace(path);
    if (added) {
      std::vector<uint8_t> bytes;
      std::string err;
      materials::Image decoded, rgba;
      if (!m_fs.read(path, bytes) || !materials::decode(bytes, path, false, decoded, &err) ||
          !materials::toRgba8(decoded, rgba) || !rgba.width || !rgba.height ||
          rgba.data.size() < size_t(rgba.width) * rgba.height * 4) {
        log("%s: terrain texture %s: %s", m_tag, path.c_str(), err.empty() ? "missing or undecodable" : err.c_str());
        return nullptr;
      }
      bake::Level level;
      level.width = rgba.width;
      level.height = rgba.height;
      rgba.data.resize(size_t(rgba.width) * rgba.height * 4);
      level.data = std::move(rgba.data);
      it->second = bake::mipChain(std::move(level), false);
    }
    return it->second.empty() ? nullptr : &it->second;
  };
  auto emit = [&](uint64_t hash, materials::Image image) {
    if (!m_textures.count(hash)) {
      m_textures.insert(hash);
      TextureData item;
      item.hash = hash;
      item.image = std::move(image);
      m_onTexture(std::move(item));
    }
    return hash;
  };
  float linear[256];
  for (int i = 0; i < 256; ++i)
    linear[i] = srgbToLinear(i / 255.0f);
  const float sq = t.squareSize > 0 ? t.squareSize : 1;
  // A detail map's mips, each with its value at the distance it is seen from.
  auto detailMips = [&](const std::vector<bake::Level> &source, float detailSize, const materials::Material &m,
                        const float strength[2], auto &&texel) {
    std::vector<bake::Level> out;
    for (size_t level = 0; level < source.size(); ++level) {
      const bake::Level &from = source[level];
      const float metresPerTexel = detailSize / float(from.width);
      const float f = strengthAt(strength, m.detailDistances, m.detailDistAtten, distanceForTexel(metresPerTexel),
                                 std::min(250.0f, m.detailDistances[3]));
      bake::Level to;
      to.width = from.width;
      to.height = from.height;
      to.data.resize(from.data.size());
      for (size_t i = 0; i < from.data.size(); i += 4)
        texel(&from.data[i], f, &to.data[i]);
      out.push_back(std::move(to));
    }
    return out;
  };
  for (size_t layer = 0; layer < names.size() && layer < 255; ++layer) {
    const materials::Material *m = m_library.findTerrain(names[layer]);
    if (!m)
      continue;
    const auto &color = m->terrainColor;
    const auto *base = chain(color.base);
    if (!base) {
      layers[layer].material = layers[layer].overlay = material(names[layer], true);
      layers[layer].metresPerUv = m->terrainTexSize > 0 ? m->terrainTexSize : 2;
      continue;
    }
    // The layer's colour at each sample: base + macro (BeamNG's sum at a middle
    // distance); its coverage as alpha.
    const float baseSize = color.baseSize > 0 ? color.baseSize : float(s) * sq;
    const bake::Level &baseLevel = bake::levelFor(*base, float((*base)[0].width) / baseSize, 1 / sq);
    const auto *macro = chain(color.macro);
    const bake::Level *macroLevel =
        macro ? &bake::levelFor(*macro, float((*macro)[0].width) / color.macroSize, 1 / sq) : nullptr;
    const float macroFactor = strengthAt(color.macroStrength, m->macroDistances, m->macroDistAtten, 50,
                                         std::min(1000.0f, m->macroDistances[3]));
    bake::Level modulation;
    modulation.width = modulation.height = s;
    modulation.data.resize(size_t(s) * s * 4);
    double sum[3] = {};
    size_t count = 0;
    std::vector<uint32_t> histogram(256, 0);
    size_t covered = 0;
    for (uint32_t y = 0; y < s; ++y)
      for (uint32_t x = 0; x < s; ++x) {
        const float px = float(x) * sq, py = float(y) * sq;
        float b[4], c[4] = {0.5f, 0.5f, 0.5f, 1};
        // Base maps: u from the terrain's corner along +x, the top row at +y.
        bake::sampleBilinear(baseLevel, px / baseSize, 1 - py / baseSize, b);
        if (macroLevel)
          bake::sampleBilinear(*macroLevel, px / color.macroSize, py / color.macroSize, c);
        uint8_t *out = &modulation.data[(size_t(y) * s + x) * 4];
        for (int ch = 0; ch < 3; ++ch)
          out[ch] = unorm8(b[ch] + (c[ch] * 2 - 1) * macroFactor);
        const bool cover = terrain::layerCoverage(field, x, y, uint8_t(layer));
        out[3] = cover ? 255 : 0;
        if (field.layers[size_t(y) * s + x] == layer) {
          for (int ch = 0; ch < 3; ++ch)
            sum[ch] += out[ch] / 255.0;
          ++count;
        }
        if (cover) {
          ++histogram[std::max({out[0], out[1], out[2]})];
          ++covered;
        }
      }
    if (!count)
      continue; // nowhere on the terrain
    float mean[3];
    for (int ch = 0; ch < 3; ++ch)
      mean[ch] = float(sum[ch] / count);
    // k: the brightest linear channel (99.9th percentile) maps to 1.
    size_t seen = 0;
    int top = 255;
    for (; top > 0; --top)
      if ((seen += histogram[top]) > covered / 1000)
        break;
    const float k = std::clamp(1.0f / std::max(linear[top], 1e-3f), 1.0f, 16.0f);
    for (size_t i = 0; i < modulation.data.size(); i += 4)
      for (int ch = 0; ch < 3; ++ch)
        modulation.data[i + ch] = linearToSrgb8(linear[modulation.data[i + ch]] * k);
    const uint64_t salt = fnv(m->name, fnv(names[layer], 0x5445524C41594552ull));
    MaterialData item;
    item.hash = salt;
    item.material = *m;
    item.modulation = emit(salt ^ 0x4D4F44, bake::encode(bake::mipChain(std::move(modulation), true),
                                                         materials::Format::BC3_SRGB));
    // Mean base roughness where the layer is (every 4th sample).
    float meanRough = 0.9f;
    if (const auto *rough = chain(m->terrainRoughness.base)) {
      const float roughSize = m->terrainRoughness.baseSize > 0 ? m->terrainRoughness.baseSize : float(s) * sq;
      double total = 0;
      size_t n = 0;
      for (uint32_t y = 0; y < s; y += 4)
        for (uint32_t x = 0; x < s; x += 4)
          if (field.layers[size_t(y) * s + x] == layer) {
            float r[4];
            bake::sampleBilinear((*rough)[0], float(x) * sq / roughSize, 1 - float(y) * sq / roughSize, r);
            total += r[0];
            ++n;
          }
      if (n)
        meanRough = float(total / n);
    }
    item.material.roughnessFactor = std::clamp(meanRough, 0.0f, 1.0f);
    // The mesh's coordinates: the detail maps' repeats.
    float uvSize = 2;
    for (const auto *map : {&color, &m->terrainNormal, &m->terrainRoughness})
      if (!map->detail.empty()) {
        uvSize = map->detailSize;
        break;
      }
    for (const auto *map : {&color, &m->terrainNormal, &m->terrainRoughness, &m->terrainHeight})
      if (!map->detail.empty() && map->detailSize != uvSize)
        log("%s: terrain layer %s: a detail map repeats every %.1f m, not %.1f m (drawn at %.1f m)", m_tag,
            names[layer].c_str(), map->detailSize, uvSize, uvSize);
    const float scale = uvSize / (float(s) * sq), offset = 0.5f / float(s);
    item.modulationTransform[0][0] = item.modulationTransform[1][1] = scale;
    item.modulationTransform[0][1] = item.modulationTransform[1][0] = 0;
    item.modulationTransform[0][2] = item.modulationTransform[1][2] = offset;
    // Albedo: BeamNG's sum as a factor of the mean colour, over k.
    const float meanLinear[3] = {std::max(srgbToLinear(mean[0]), 1e-4f), std::max(srgbToLinear(mean[1]), 1e-4f),
                                 std::max(srgbToLinear(mean[2]), 1e-4f)};
    if (const auto *detail = chain(color.detail)) {
      auto mips = detailMips(*detail, uvSize, *m, color.detailStrength, [&](const uint8_t *d, float f, uint8_t *out) {
        for (int ch = 0; ch < 3; ++ch) {
          const float value = std::clamp(mean[ch] + (d[ch] / 255.0f * 2 - 1) * f, 0.0f, 1.0f);
          out[ch] = linearToSrgb8(srgbToLinear(value) / meanLinear[ch] / k);
        }
        out[3] = 255;
      });
      // BeamNG's ambient occlusion (its detail AO: sand's dimples, the gaps
      // between stones) darkens the light the colour returns. Remix has no
      // occlusion map, so a share of it (BEAMPT_TERRAIN_AO, default 0.5, of
      // BeamNG's sum base + (detail x 2 - 1) x strength, the base taken as 1)
      // goes into the colour, fading with distance as the detail does.
      static const float aoShare = [] {
        const char *v = std::getenv("BEAMPT_TERRAIN_AO");
        return v ? std::clamp(float(std::atof(v)), 0.0f, 1.0f) : 0.5f;
      }();
      const auto &aoMap = m->terrainAo;
      if (const auto *ao = aoShare > 0 ? chain(aoMap.detail) : nullptr) {
        for (auto &level : mips) {
          const float metresPerTexel = uvSize / float(level.width);
          const float f = strengthAt(aoMap.detailStrength, m->detailDistances, m->detailDistAtten,
                                     distanceForTexel(metresPerTexel), std::min(250.0f, m->detailDistances[3]));
          if (f <= 0)
            continue;
          // The AO map's mip of about this level's texel size (its repeat may differ).
          const float aoSize = aoMap.detailSize > 0 ? aoMap.detailSize : uvSize;
          const bake::Level &aoLevel = bake::levelFor(*ao, float((*ao)[0].width) / aoSize, float(level.width) / uvSize);
          for (uint32_t y = 0; y < level.height; ++y)
            for (uint32_t x = 0; x < level.width; ++x) {
              float a[4];
              const float u = (x + 0.5f) / level.width * uvSize / aoSize, v = (y + 0.5f) / level.height * uvSize / aoSize;
              bake::sampleBilinear(aoLevel, u, v, a);
              const float occlusion = std::clamp(1 + (a[0] * 2 - 1) * f, 0.0f, 1.0f);
              const float factor = 1 - aoShare * (1 - occlusion);
              uint8_t *out = &level.data[(size_t(y) * level.width + x) * 4];
              for (int ch = 0; ch < 3; ++ch)
                out[ch] = linearToSrgb8(linear[out[ch]] * factor);
            }
        }
      }
      item.albedo = emit(salt ^ 0xA1BED0, bake::encode(mips, materials::Format::BC1_SRGB));
    } else {
      for (int ch = 0; ch < 3; ++ch)
        item.material.baseColorFactor[ch] = 1 / k;
    }
    if (const auto *detail = chain(m->terrainRoughness.detail)) {
      auto mips = detailMips(*detail, uvSize, *m, m->terrainRoughness.detailStrength,
                             [&](const uint8_t *d, float f, uint8_t *out) {
                               out[0] = out[1] = out[2] = unorm8(meanRough + (d[0] / 255.0f * 2 - 1) * f);
                               out[3] = 255;
                             });
      item.roughness = emit(salt ^ 0x2006, bake::encode(mips, materials::Format::BC1));
    }
    if (const auto *detail = chain(m->terrainNormal.detail)) {
      // BeamNG's decode (decodeNormalBC5) flips green; the mesh's v runs along
      // +y as BeamNG's coordinates do, so the result is a DX tangent map.
      auto mips = detailMips(*detail, uvSize, *m, m->terrainNormal.detailStrength,
                             [&](const uint8_t *d, float f, uint8_t *out) {
                               const float x = d[0] / 255.0f * 2 - 1, y = -(d[1] / 255.0f * 2 - 1);
                               const float z = std::sqrt(std::max(0.0f, 1 - x * x - y * y));
                               const float n[3] = {x * f, y * f, 1 - f + z * f};
                               const float len = std::max(std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]), 1e-6f);
                               for (int ch = 0; ch < 3; ++ch)
                                 out[ch] = unorm8(n[ch] / len * 0.5f + 0.5f);
                               out[3] = 255;
                             });
      item.normal = emit(salt ^ 0x4E4F524D, bake::pack(mips, materials::Format::RGBA8));
    }
    // The sheet's blend mask from the detail height h (BeamNG: height + 2 x
    // layer weight against the layers below; a layer takes over within 0.5 of
    // height): the takeover's centre g = 0.475 - (h x 2 - 1) x strength / 4 in
    // coverage, its half width r 0.094.
    const float heightStrength = m->terrainHeight.detailStrength[0];
    auto maskTexel = [&](float h, uint8_t *out) {
      out[0] = unorm8(0.094f);
      out[1] = unorm8(0.475f - (h * 2 - 1) * heightStrength / 4);
      out[2] = 0;
      out[3] = 255;
    };
    bake::Level mask;
    float maskScale = 1;
    if (const auto *height = chain(m->terrainHeight.detail)) {
      mask.width = (*height)[0].width;
      mask.height = (*height)[0].height;
      mask.data.resize((*height)[0].data.size());
      for (size_t i = 0; i < mask.data.size(); i += 4)
        maskTexel((*height)[0].data[i] / 255.0f, &mask.data[i]);
      maskScale = uvSize / m->terrainHeight.detailSize;
    } else {
      mask.width = mask.height = 4;
      mask.data.resize(64);
      for (size_t i = 0; i < mask.data.size(); i += 4)
        maskTexel(0.5f, &mask.data[i]);
    }
    MaterialData overlay = item;
    overlay.hash = salt ^ 0x4F5645524C4159ull;
    overlay.blendMask = emit(salt ^ 0x4D41534B, bake::encode(bake::mipChain(std::move(mask), false),
                                                             materials::Format::BC1));
    overlay.blendMaskScale = maskScale;
    for (MaterialData *entry : {&item, &overlay})
      if (m_materials.insert(entry->hash).second) {
        MaterialData copy = *entry;
        m_onMaterial(std::move(copy));
      }
    layers[layer].material = item.hash;
    layers[layer].overlay = overlay.hash;
    layers[layer].metresPerUv = uvSize;
    log("%s: terrain layer %s: mean colour (%.2f %.2f %.2f), roughness %.2f, k %.2f, detail every %.1f m, macro "
        "%.2f every %.0f m, %zu samples",
        m_tag, names[layer].c_str(), mean[0], mean[1], mean[2], meanRough, k, uvSize, macro ? macroFactor : 0.0f,
        color.macroSize, count);
  }
  return layers;
}

namespace {

// Vehicle glass: an alpha-blended, smooth, non-metallic v1.5 material
// (vivace_glass: PreMulAlpha, roughness 0). Logos, frit and the metallic
// inner glass layers are rougher or metallic and stay blended sheets.
bool isGlass(const materials::Material &m) {
  static const bool enabled = [] {
    const char *v = std::getenv("BEAMPT_VEHICLE_GLASS");
    return !(v && v[0] == '0');
  }();
  if (!enabled || !m.version15 || !m.translucent || m.layers.size() != 1)
    return false;
  const std::string &op = m.translucentBlendOp;
  if (_stricmp(op.c_str(), "Add") == 0 || _stricmp(op.c_str(), "AddAlpha") == 0 || _stricmp(op.c_str(), "Mul") == 0 ||
      _stricmp(op.c_str(), "None") == 0)
    return false;
  const auto &l = m.layers[0];
  return l.roughnessFactor >= 0 && l.roughnessFactor <= 0.05f && l.roughness.empty() && l.metallicFactor <= 0 &&
         l.metallic.empty();
}

// An RGBA8 source for compositing: its largest mip, sampled at texel centres
// of the output (bilinear, so a source twice the output's size is box
// filtered).
struct Source {
  bake::Level level;
  bool ok() const { return level.width > 0; }
  void at(float u, float v, float out[4]) const { bake::sampleBilinear(level, u, v, out); }
};

} // namespace

bool Preparer::composite(const materials::Material &m, const Paint *paints, MaterialData &item) {
  std::unordered_map<std::string, Source> sources;
  auto load = [&](const std::string &path) -> const Source * {
    if (path.empty() || path[0] == '@')
      return nullptr;
    auto [it, inserted] = sources.try_emplace(path);
    if (inserted) {
      std::vector<uint8_t> bytes;
      materials::Image image, rgba;
      std::string err;
      if (m_fs.read(path, bytes) && materials::decode(bytes, path, false, image, &err) &&
          materials::toRgba8(image, rgba) && rgba.width && rgba.height) {
        it->second.level.width = rgba.width;
        it->second.level.height = rgba.height;
        it->second.level.data = std::move(rgba.data);
      } else {
        log("%s: texture %s: %s", m_tag, path.c_str(), err.empty() ? "missing" : err.c_str());
      }
    }
    return it->second.ok() ? &it->second : nullptr;
  };
  struct LayerSources {
    const Source *color, *normal, *rough, *metal, *opacity, *coat, *coatRough, *palette;
  };
  std::vector<LayerSources> ls;
  uint32_t width = 0, height = 0;
  std::string normalPath;
  bool oneNormal = true;
  for (const auto &l : m.layers) {
    LayerSources s = {load(l.baseColor),  load(l.normal),    load(l.roughness), load(l.metallic),
                      load(l.opacity),    load(l.clearCoat), load(l.clearCoatRoughness), load(l.palette)};
    for (const Source *src : {s.color, s.normal, s.rough, s.metal, s.opacity, s.coat, s.coatRough})
      if (src) {
        width = std::max(width, src->level.width);
        height = std::max(height, src->level.height);
      }
    if (&l == &m.layers.front())
      normalPath = l.normal;
    else if (l.normal != normalPath)
      oneNormal = false;
    ls.push_back(s);
  }
  if (!width || !height)
    width = height = 4;
  static const uint32_t limit = [] {
    const char *v = std::getenv("BEAMPT_VEHICLE_BAKE_SIZE");
    return uint32_t(std::clamp(v ? std::atoi(v) : 2048, 16, 8192));
  }();
  while (width > limit || height > limit) {
    width = std::max(1u, width / 2);
    height = std::max(1u, height / 2);
  }
  const size_t n = size_t(width) * height;
  bake::Level albedo, rough, metal, weight, tint, normal;
  for (bake::Level *l : {&albedo, &rough, &metal, &weight, &tint, &normal}) {
    l->width = width;
    l->height = height;
    l->data.assign(n * 4, 255);
  }
  bool anyAlpha = false;
  double coatSum = 0;
  for (uint32_t y = 0; y < height; ++y)
    for (uint32_t x = 0; x < width; ++x) {
      const float u = (x + 0.5f) / width, v = (y + 0.5f) / height;
      float outColor[3] = {0, 0, 0}, outOpacity = 1, outRough = 1, outMetal = 0, outCoat = 0, outCoatRough = 1;
      float outNormal[3] = {0, 0, 1};
      for (size_t i = 0; i < m.layers.size(); ++i) {
        const auto &l = m.layers[i];
        const LayerSources &s = ls[i];
        float t[4];
        float color[3] = {l.baseColorFactor[0], l.baseColorFactor[1], l.baseColorFactor[2]};
        if (s.color) {
          s.color->at(u, v, t);
          for (int c = 0; c < 3; ++c)
            color[c] *= srgbToLinear(t[c]);
        }
        float opacity = std::clamp(l.baseColorFactor[3] * l.opacityFactor, 0.0f, 1.0f);
        if (s.opacity) {
          s.opacity->at(u, v, t);
          opacity *= t[0];
        }
        float r = l.roughnessFactor >= 0 ? l.roughnessFactor : 1;
        float mt = l.metallicFactor >= 0 ? l.metallicFactor : 0;
        float cc = l.clearCoatFactor >= 0 ? l.clearCoatFactor : 0;
        float ccr = l.clearCoatRoughnessFactor >= 0 ? l.clearCoatRoughnessFactor : 1;
        // shadergen.h.hlsl getColorPalette: red, green and blue (normalized,
        // times alpha) pick the three paints, the rest is unpainted (1).
        if (s.palette && paints) {
          s.palette->at(u, v, t);
          const float sum = t[0] + t[1] + t[2] + 1e-10f;
          const float w[3] = {t[0] / sum * t[3], t[1] / sum * t[3], t[2] / sum * t[3]};
          const float rest = 1 - t[3];
          float pc[3] = {rest, rest, rest}, pd[4] = {rest, rest, rest, rest};
          for (int k = 0; k < 3; ++k) {
            for (int c = 0; c < 3; ++c)
              pc[c] += w[k] * paints[k].color[c];
            pd[0] += w[k] * paints[k].roughness;
            pd[1] += w[k] * paints[k].metallic;
            pd[2] += w[k] * paints[k].clearCoat;
            pd[3] += w[k] * paints[k].clearCoatRoughness;
          }
          for (int c = 0; c < 3; ++c)
            color[c] *= pc[c];
          r *= pd[0];
          mt *= pd[1];
          cc *= pd[2];
          ccr *= pd[3];
        } else if (l.instanceDiffuse && paints) {
          for (int c = 0; c < 3; ++c)
            color[c] *= paints[0].color[c];
        }
        if (s.rough) {
          s.rough->at(u, v, t);
          r *= t[0];
        }
        if (s.metal) {
          s.metal->at(u, v, t);
          mt *= t[0];
        }
        if (s.coat) {
          s.coat->at(u, v, t);
          cc *= t[0];
        }
        if (s.coatRough) {
          s.coatRough->at(u, v, t);
          ccr *= t[0];
        }
        float nrm[3] = {0, 0, 1};
        if (s.normal) {
          s.normal->at(u, v, t);
          nrm[0] = (t[0] * 2 - 1) * l.normalStrength;
          nrm[1] = (t[1] * 2 - 1) * l.normalStrength;
          nrm[2] = std::sqrt(std::max(0.0f, 1 - std::min(1.0f, nrm[0] * nrm[0] + nrm[1] * nrm[1])));
        }
        const float k = i == 0 ? 1 : opacity;
        auto mix = [k](float &a, float b) { a += (b - a) * k; };
        for (int c = 0; c < 3; ++c) {
          mix(outColor[c], color[c]);
          mix(outNormal[c], nrm[c]);
        }
        mix(outOpacity, opacity);
        mix(outRough, r);
        mix(outMetal, mt);
        mix(outCoat, cc);
        mix(outCoatRough, ccr);
      }
      const size_t o = (size_t(y) * width + x) * 4;
      for (int c = 0; c < 3; ++c)
        albedo.data[o + c] = linearToSrgb8(outColor[c]);
      albedo.data[o + 3] = unorm8(outOpacity);
      anyAlpha = anyAlpha || albedo.data[o + 3] < 255;
      rough.data[o] = rough.data[o + 1] = rough.data[o + 2] = unorm8(outRough);
      metal.data[o] = metal.data[o + 1] = metal.data[o + 2] = unorm8(outMetal);
      weight.data[o] = unorm8(outCoat);
      weight.data[o + 1] = weight.data[o + 2] = 0;
      tint.data[o + 3] = unorm8(std::max(0.02f, outCoatRough)); // gbuffer.hlsl: at least 0.02
      coatSum += outCoat;
      const float len = std::sqrt(outNormal[0] * outNormal[0] + outNormal[1] * outNormal[1] + outNormal[2] * outNormal[2]);
      for (int c = 0; c < 3; ++c)
        normal.data[o + c] = unorm8((len > 0 ? outNormal[c] / len : (c == 2 ? 1.0f : 0.0f)) * 0.5f + 0.5f);
    }
  auto emit = [&](bake::Level level, uint64_t hash, bool srgb, materials::Format format) {
    if (!m_textures.insert(hash).second)
      return hash;
    TextureData t;
    t.hash = hash;
    auto chain = bake::mipChain(std::move(level), srgb);
    t.image = format == materials::Format::RGBA8 ? bake::pack(chain, format) : bake::encode(chain, format);
    m_onTexture(std::move(t));
    return hash;
  };
  const uint64_t base = item.hash;
  const bool cutout = anyAlpha && (m.alphaTest || m.translucent);
  item.albedo = emit(std::move(albedo), fnv("albedo", base), true,
                     cutout ? materials::Format::BC3_SRGB : materials::Format::BC1_SRGB);
  item.alphaFromAlbedo = cutout;
  item.roughness = emit(std::move(rough), fnv("roughness", base), false, materials::Format::BC1);
  item.metallic = emit(std::move(metal), fnv("metallic", base), false, materials::Format::BC1);
  if (coatSum > 0) {
    item.coat.weight = 1;
    item.coat.roughness = 1;
    item.coat.weightMap = emit(std::move(weight), fnv("coat", base), false, materials::Format::BC1);
    item.coat.tintMap = emit(std::move(tint), fnv("coatRoughness", base), false, materials::Format::BC3);
  }
  // One normal map for every layer: as it is; else the lerped normals.
  if (oneNormal)
    item.normal = texture(normalPath, false);
  else
    item.normal = emit(std::move(normal), fnv("normal", base), false, materials::Format::RGBA8);
  for (const auto &l : m.layers)
    if (!l.emissive.empty()) {
      item.emissive = texture(l.emissive, true);
      break;
    }
  // The composite carries the factors: the material's constants are neutral.
  item.material.baseColorFactor[0] = item.material.baseColorFactor[1] = item.material.baseColorFactor[2] = 1;
  item.material.baseColorFactor[3] = 1;
  item.material.roughnessFactor = 1;
  item.material.metallicFactor = 1;
  log("%s: %s: %zu layers composited at %ux%u%s%s", m_tag, m.name.c_str(), m.layers.size(), width, height,
      coatSum > 0 ? ", clear coat" : "", m.palette && paints ? ", painted" : "");
  return true;
}

void Preparer::detailNormal(const materials::Material &m, const float *uvDensity, MaterialData &item) {
  static const bool enabled = [] {
    const char *v = std::getenv("BEAMPT_DETAIL_NORMALS");
    return !(v && v[0] == '0');
  }();
  if (!enabled || !uvDensity)
    return;
  // On a clear-coated layer (car paint's orange peel) only: the triplanar
  // projection has no direction, and seams' stitches and perforations do.
  for (const auto &l : m.layers) {
    if (l.detailNormal.empty() || !(l.clearCoatFactor > 0))
      continue;
    const float density = uvDensity[l.detailUv == 1 ? 1 : 0];
    const float scale = std::sqrt(std::abs(l.detailScale[0] * l.detailScale[1]));
    if (!(density > 0) || !(scale > 0) || !(l.detailStrength > 0))
      return;
    item.detail.map = texture(l.detailNormal, false);
    item.detail.repeats = density * scale;
    static const float strengthScale = [] {
      const char *v = std::getenv("BEAMPT_DETAIL_SCALE");
      return v ? std::max(0.0f, float(std::atof(v))) : 1.0f;
    }();
    item.detail.strength = std::clamp(l.detailStrength * strengthScale, 0.0f, 1.0f);
    if (item.detail.map)
      log("%s: %s: detail normal %s, %.0f repeats per metre, strength %.2f", m_tag, m.name.c_str(),
          l.detailNormal.c_str(), item.detail.repeats, item.detail.strength);
    return;
  }
}

uint64_t Preparer::material(const std::string &name, bool terrain, uint64_t salt, const Paint *paints,
                            const float *uvDensity) {
  const materials::Material *m = terrain ? m_library.findTerrain(name) : m_library.find(name);
  if (!m)
    return 0;
  const bool painted = paints && (m->instanceDiffuse || m->palette);
  const uint64_t hash = fnv(m->name, (terrain ? 0x54455252ull : 0x4D4154ull) ^ (painted ? salt : 0));
  if (m_materials.count(hash))
    return hash;
  m_materials.insert(hash);
  MaterialData item;
  item.hash = hash;
  item.material = *m;
  item.opaque = m->translucent && _stricmp(m->translucentBlendOp.c_str(), "None") == 0;
  if (item.opaque)
    item.material.translucent = false;
  const bool glass = paints && !terrain && isGlass(*m);
  // Layers, a palette or a clear coat map: composited (vehicles).
  if (paints && !terrain && !glass && m->version15 && !m->layers.empty() &&
      (m->layers.size() > 1 || m->palette) && composite(item.material, painted ? paints : nullptr, item)) {
    detailNormal(*m, uvDensity, item);
    m_onMaterial(std::move(item));
    return hash;
  }
  if (painted)
    for (int i = 0; i < 3; ++i)
      item.tint[i] = paints[0].color[i];
  // An opacity map becomes the albedo's alpha (Remix tests albedo alpha).
  const bool cutout = !glass && !m->opacity.empty() && (m->alphaTest || item.material.translucent);
  item.albedo = texture(m->baseColor, true, cutout ? m->opacity : std::string{});
  item.alphaFromAlbedo = cutout;
  item.normal = texture(m->normal, false);
  item.roughness = texture(m->roughness, false);
  item.metallic = texture(m->metallic, false);
  item.emissive = texture(m->emissive, true);
  if (m->version15 && !m->layers.empty()) {
    const auto &l = m->layers[0];
    if (l.clearCoatFactor > 0) {
      item.coat.weight = l.clearCoatFactor;
      item.coat.roughness = std::max(0.02f, l.clearCoatRoughnessFactor >= 0 ? l.clearCoatRoughnessFactor : 1.0f);
      // Its red is the weight; a grey map's green (fuzz) meets a zero fuzz weight.
      item.coat.weightMap = texture(l.clearCoat, false);
    }
  }
  if (paints && !terrain && !glass)
    detailNormal(*m, uvDensity, item);
  if (glass) {
    item.glass.enabled = true;
    // The opaque share: one less the opacity, as its transmission weight.
    const auto &l = m->layers[0];
    float mean[3] = {l.baseColorFactor[0], l.baseColorFactor[1], l.baseColorFactor[2]};
    std::vector<uint8_t> bytes;
    materials::Image image, rgba;
    if (!l.baseColor.empty() && m_fs.read(l.baseColor, bytes) && materials::decode(bytes, l.baseColor, false, image) &&
        materials::toRgba8(image, rgba) && rgba.width) {
      double sum[3] = {0, 0, 0};
      const size_t count = size_t(rgba.width) * rgba.height;
      for (size_t i = 0; i < count; ++i)
        for (int c = 0; c < 3; ++c)
          sum[c] += srgbToLinear(rgba.data[4 * i + c] / 255.0f);
      for (int c = 0; c < 3; ++c)
        mean[c] *= float(sum[c] / double(count));
    }
    std::copy_n(mean, 3, item.glass.baseColor);
    item.albedo = 0;
    if (!l.opacity.empty()) {
      bytes.clear();
      materials::Image op, opRgba;
      if (m_fs.read(l.opacity, bytes) && materials::decode(bytes, l.opacity, false, op) &&
          materials::toRgba8(op, opRgba) && opRgba.width) {
        bake::Level level;
        level.width = opRgba.width;
        level.height = opRgba.height;
        level.data.assign(size_t(level.width) * level.height * 4, 255);
        const float opacityScale = std::clamp(l.baseColorFactor[3] * l.opacityFactor, 0.0f, 1.0f);
        for (size_t i = 0; i < size_t(level.width) * level.height; ++i) {
          level.data[4 * i] = unorm8(1 - opRgba.data[4 * i] / 255.0f * opacityScale);
          level.data[4 * i + 1] = level.data[4 * i + 2] = 0;
        }
        const uint64_t th = fnv("transmission", hash);
        if (m_textures.insert(th).second) {
          TextureData t;
          t.hash = th;
          t.image = bake::encode(bake::mipChain(std::move(level), false), materials::Format::BC1);
          m_onTexture(std::move(t));
        }
        item.glass.transmissionMap = th;
      }
    }
    log("%s: %s: glass, opaque share colour (%.3f %.3f %.3f)%s", m_tag, m->name.c_str(), mean[0], mean[1], mean[2],
        item.glass.transmissionMap ? ", by its opacity map" : "");
  }
  m_onMaterial(std::move(item));
  return hash;
}

uint64_t Preparer::water(const scene::Water &w, float &metresPerUv, WaterMedium &medium) {
  // Its ripples: the finest layer is the base the mesh coordinates repeat;
  // the other two scroll at their own rates over Remix's two derived layers.
  int order[3] = {0, 1, 2};
  auto area = [&](int i) { return std::max(w.ripples[i].scale[0], w.ripples[i].scale[1]); };
  std::sort(order, order + 3, [&](int a, int b) { return area(a) < area(b); });
  metresPerUv = std::max(0.25f, area(order[0]));
  float color[3];
  for (int i = 0; i < 3; ++i)
    color[i] = srgbToLinear(w.baseColor[i]);
  // BeamNG's depth gradient multiplies the colour; its deep end is the body's.
  float ramp[3] = {1, 1, 1};
  if (!w.depthGradientTex.empty()) {
    std::vector<uint8_t> bytes;
    materials::Image image, rgba;
    if (m_fs.read(w.depthGradientTex, bytes) && materials::decode(bytes, w.depthGradientTex, true, image) &&
        materials::toRgba8(image, rgba) && rgba.width > 0) {
      const uint8_t *texel = rgba.data.data() + 4 * size_t(rgba.width - 1);
      for (int i = 0; i < 3; ++i)
        ramp[i] = srgbToLinear(texel[i] / 255.0f);
    }
  }
  static const float colorScale = [] {
    const char *v = std::getenv("BEAMPT_WATER_COLOR_SCALE");
    return v ? float(std::atof(v)) : 1.0f;
  }();
  // Torque's water fog: 1 - exp(-density x (depth - offset)); a linear fade
  // to the colour at offset + 2.5 / density keeps about the same look.
  const float density = std::max(w.fogDensity, 1e-3f);
  const float fogStart = w.fogDensityOffset, fogEnd = std::max(fogStart + 2.5f / density, fogStart + 0.1f);
  char key[256];
  std::snprintf(key, sizeof(key), "water#%s#%s#%.3f %.3f %.3f#%.3f %.3f#%.3f#%.3f", w.rippleTex.c_str(),
                w.depthGradientTex.c_str(), w.baseColor[0], w.baseColor[1], w.baseColor[2], fogStart, fogEnd,
                metresPerUv, w.rippleMagnitude);
  const uint64_t hash = fnv(key, 0x574154ull);
  for (int i = 0; i < 3; ++i)
    medium.color[i] = std::clamp(color[i] * ramp[i] * colorScale, 0.0f, 1.0f);
  if (w.hasUnderwaterColor)
    for (int i = 0; i < 3; ++i)
      medium.color[i] = std::clamp(srgbToLinear(w.underwaterColor[i]) * ramp[i] * colorScale, 0.0f, 1.0f);
  medium.fogEnd = fogEnd;
  if (m_materials.count(hash))
    return hash;
  m_materials.insert(hash);
  MaterialData item;
  item.hash = hash;
  item.material.name = w.name.empty() ? "water" : w.name;
  // The ripple map at BeamNG's strength: its layers' mean magnitude times
  // overallRippleMagnitude scales the normals' slope (BEAMPT_RIPPLE_SCALE
  // multiplies it).
  static const float rippleScale = [] {
    const char *v = std::getenv("BEAMPT_RIPPLE_SCALE");
    return v ? std::max(0.0f, float(std::atof(v))) : 1.0f;
  }();
  const float slope = std::clamp(
      w.rippleMagnitude * (w.ripples[0].magnitude + w.ripples[1].magnitude + w.ripples[2].magnitude) / 3 * rippleScale,
      0.0f, 1.0f);
  {
    std::vector<uint8_t> bytes;
    materials::Image decoded, rgba;
    if (m_fs.read(w.rippleTex, bytes) && materials::decode(bytes, w.rippleTex, false, decoded) &&
        materials::toRgba8(decoded, rgba) && rgba.width && rgba.height) {
      bake::Level level;
      level.width = rgba.width;
      level.height = rgba.height;
      rgba.data.resize(size_t(rgba.width) * rgba.height * 4);
      level.data = std::move(rgba.data);
      auto mips = bake::mipChain(std::move(level), false);
      for (auto &l : mips)
        for (size_t i = 0; i < l.data.size(); i += 4) {
          const float x = (l.data[i] / 255.0f * 2 - 1) * slope, y = (l.data[i + 1] / 255.0f * 2 - 1) * slope;
          const float z = std::sqrt(std::max(0.0f, 1 - x * x - y * y));
          const float len = std::max(std::sqrt(x * x + y * y + z * z), 1e-6f);
          l.data[i] = unorm8(x / len * 0.5f + 0.5f);
          l.data[i + 1] = unorm8(y / len * 0.5f + 0.5f);
          l.data[i + 2] = unorm8(z / len * 0.5f + 0.5f);
          l.data[i + 3] = 255;
        }
      const uint64_t textureHash = fnv(w.rippleTex, 0x5249504Cull ^ uint64_t(slope * 1000));
      if (!m_textures.count(textureHash)) {
        m_textures.insert(textureHash);
        TextureData t;
        t.hash = textureHash;
        t.image = bake::pack(mips, materials::Format::RGBA8);
        m_onTexture(std::move(t));
      }
      item.normal = textureHash;
    } else {
      item.normal = texture(w.rippleTex, false);
    }
  }
  item.water.enabled = true;
  for (int i = 0; i < 3; ++i)
    item.water.color[i] = std::clamp(color[i] * ramp[i] * colorScale, 0.0f, 1.0f);
  item.water.fogStart = fogStart;
  item.water.fogEnd = fogEnd;
  for (int l = 0; l < 3; ++l) {
    const auto &r = w.ripples[order[l]];
    const float length = std::max(std::hypot(r.direction[0], r.direction[1]), 1e-6f);
    item.water.scroll[l][0] = r.direction[0] / length * r.speed;
    item.water.scroll[l][1] = r.direction[1] / length * r.speed;
  }
  log("%s: water %s: colour %.3f %.3f %.3f (base %.2f %.2f %.2f, gradient %.2f %.2f %.2f), fog %.1f to %.1f m, "
      "ripples every %.1f m (%s, slope %.2f)",
      m_tag, item.material.name.c_str(), item.water.color[0], item.water.color[1], item.water.color[2],
      w.baseColor[0], w.baseColor[1], w.baseColor[2], ramp[0], ramp[1], ramp[2], fogStart, fogEnd, metresPerUv,
      item.normal ? "normal map" : "no normal map", slope);
  m_onMaterial(std::move(item));
  return hash;
}

uint64_t Preparer::foam(const scene::Water &w) {
  const uint64_t hash = fnv("foam#" + w.foamTex, 0x464F414Dull);
  if (m_materials.count(hash))
    return hash;
  uint64_t albedo = texture(w.foamTex, true);
  if (!albedo && !w.foamTexLevel.empty() && w.foamTexLevel != w.foamTex)
    albedo = texture(w.foamTexLevel, true);
  if (!albedo) {
    log("%s: water %s: no foam texture %s", m_tag, w.name.c_str(), w.foamTex.c_str());
    return 0;
  }
  m_materials.insert(hash);
  MaterialData item;
  item.hash = hash;
  item.material.name = "foam";
  item.material.roughnessFactor = 0.8f;
  item.albedo = albedo;
  m_onMaterial(std::move(item));
  return hash;
}

uint64_t Preparer::wetGround() {
  const uint64_t hash = fnv("wet-ground", 0x574554ull);
  if (m_materials.count(hash))
    return hash;
  m_materials.insert(hash);
  MaterialData item;
  item.hash = hash;
  item.material.name = "wet ground";
  // Black over the ground by the darkening: its colour times 1 - darkening.
  item.material.baseColorFactor[0] = item.material.baseColorFactor[1] = item.material.baseColorFactor[2] = 0;
  item.material.roughnessFactor = 0.3f;
  m_onMaterial(std::move(item));
  return hash;
}

void Cache::createTexture(remixapi_Interface &api, TextureData &t) {
  if (m_textures.count(t.hash))
    return;
  remixapi_TextureInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
  info.hash = t.hash;
  info.width = t.image.width;
  info.height = t.image.height;
  info.depth = 1;
  info.mipLevels = std::max(1u, t.image.mips);
  info.format = remixFormat(t.image.format);
  info.data = t.image.data.data();
  info.dataSize = t.image.data.size();
  remixapi_TextureInfoGenerateMipsEXT mips = {};
  mips.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_GENERATE_MIPS_EXT;
  mips.generate = 1;
  if (t.image.mips <= 1)
    info.pNext = &mips;
  remixapi_TextureHandle handle = nullptr;
  if (api.CreateTexture(&info, &handle) == REMIXAPI_ERROR_CODE_SUCCESS)
    m_textures[t.hash] = handle;
  else
    log("assets: CreateTexture failed (%ux%u format %d)", info.width, info.height, int(info.format));
}

remixapi_MaterialHandle Cache::createMaterial(remixapi_Interface &api, uint64_t hash, const MaterialData *item) {
  if (auto it = m_materials.find(hash); it != m_materials.end() && it->second)
    return it->second;
  auto has = [&](uint64_t h) { return h && m_textures.count(h); };
  HashPath albedo(item ? item->albedo : 0), normal(item ? item->normal : 0), rough(item ? item->roughness : 0),
      metal(item ? item->metallic : 0), emissive(item ? item->emissive : 0);
  remixapi_MaterialInfoOpaqueEXT opaque = {};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {1, 1, 1};
  opaque.opacityConstant = 1;
  opaque.roughnessConstant = 0.7f;
  opaque.metallicConstant = 0;
  opaque.alphaTestType = 7; // always
  remixapi_MaterialNormalEncodingEXT encoding = {};
  encoding.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_ENCODING_EXT;
  static const bool normalGl = envFlag("BEAMPT_NORMAL_GL", false);
  encoding.encoding = normalGl ? 3 : 2;
  remixapi_MaterialInfoPbrEXT pbr = {};
  pbr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PBR_EXT;
  pbr.enabled = 1;
  remixapi_MaterialInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  info.hash = hash;
  info.filterMode = 1;
  info.wrapModeU = info.wrapModeV = 1;
  if (item) {
    const auto &m = item->material;
    opaque.albedoConstant = {m.baseColorFactor[0] * item->tint[0], m.baseColorFactor[1] * item->tint[1],
                             m.baseColorFactor[2] * item->tint[2]};
    opaque.opacityConstant = std::clamp(m.baseColorFactor[3], 0.0f, 1.0f);
    if (m.roughnessFactor >= 0)
      opaque.roughnessConstant = std::clamp(m.roughnessFactor, 0.0f, 1.0f);
    else if (m.translucent && !has(item->roughness))
      opaque.roughnessConstant = 0.05f;
    if (m.metallicFactor >= 0)
      opaque.metallicConstant = std::clamp(m.metallicFactor, 0.0f, 1.0f);
    if (has(item->albedo))
      info.albedoTexture = albedo.text;
    if (has(item->normal)) {
      info.normalTexture = normal.text;
      pbr.pNext = &encoding;
    }
    if (has(item->roughness))
      opaque.roughnessTexture = rough.text;
    if (has(item->metallic))
      opaque.metallicTexture = metal.text;
    if (has(item->emissive)) {
      info.emissiveTexture = emissive.text;
      info.emissiveIntensity = 1;
      info.emissiveColorConstant = {m.emissiveFactor[0], m.emissiveFactor[1], m.emissiveFactor[2]};
    }
    if (m.translucent) {
      opaque.useDrawCallAlphaState = 0;
      opaque.blendType_hasvalue = 1;
      if (_stricmp(m.translucentBlendOp.c_str(), "Add") == 0)
        opaque.blendType_value = 6; // ONE, ONE
      else if (_stricmp(m.translucentBlendOp.c_str(), "AddAlpha") == 0)
        opaque.blendType_value = 1; // SRC_ALPHA, ONE
      else if (_stricmp(m.translucentBlendOp.c_str(), "Mul") == 0)
        opaque.blendType_value = 7; // DST_COLOR, ZERO
      else
        opaque.blendType_value = 0; // SRC_ALPHA, ONE_MINUS_SRC_ALPHA (PreMulAlpha / LerpAlpha)
    }
    if (m.alphaTest || (!m.translucent && item->alphaFromAlbedo)) {
      opaque.alphaTestType = 6; // greater or equal
      opaque.alphaReferenceValue = uint8_t(std::clamp(m.alphaTest ? m.alphaRef : 64, 1, 255));
    }
  }
  remixapi_MaterialColorModulationEXT modulation = {};
  HashPath modulationPath(item ? item->modulation : 0);
  if (item && has(item->modulation)) {
    modulation.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_COLOR_MODULATION_EXT;
    modulation.texture = modulationPath.text;
    std::memcpy(modulation.transform, item->modulationTransform, sizeof(modulation.transform));
    modulation.pNext = pbr.pNext;
    pbr.pNext = &modulation;
  }
  remixapi_MaterialBlendModulationEXT blend = {};
  HashPath maskPath(item ? item->blendMask : 0);
  if (item && has(item->blendMask)) {
    blend.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_BLEND_MODULATION_EXT;
    blend.maskTexture = maskPath.text;
    blend.transform[0][0] = blend.transform[1][1] = item->blendMaskScale;
    blend.pNext = pbr.pNext;
    pbr.pNext = &blend;
  }
  opaque.pNext = &pbr;
  info.pNext = &opaque;
  // Water: a translucent body (SourcePT's water).
  remixapi_MaterialNormalEncodingEXT waterEncoding = {};
  remixapi_MaterialNormalScrollEXT scroll = {};
  remixapi_MaterialTranslucentFogEXT fade = {};
  remixapi_MaterialInfoTranslucentEXT translucent = {};
  if (item && item->water.enabled) {
    const auto &w = item->water;
    const void *next = nullptr;
    if (has(item->normal)) {
      waterEncoding.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_ENCODING_EXT;
      waterEncoding.encoding = 5; // tangent DX, three scrolled layers
      scroll.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_SCROLL_EXT;
      scroll.pNext = &waterEncoding;
      scroll.layers = 3;
      std::memcpy(scroll.base, w.scroll[0], sizeof(scroll.base));
      std::memcpy(scroll.layer1, w.scroll[1], sizeof(scroll.layer1));
      std::memcpy(scroll.layer2, w.scroll[2], sizeof(scroll.layer2));
      next = &scroll;
      info.normalTexture = normal.text;
    } else {
      info.normalTexture = nullptr;
    }
    fade.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_TRANSLUCENT_FOG_EXT;
    fade.pNext = next;
    fade.fogStart = w.fogStart;
    fade.fogEnd = w.fogEnd;
    fade.refractTint = {1, 1, 1};
    translucent.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    translucent.pNext = &fade;
    translucent.refractiveIndex = 1.333f;
    translucent.transmittanceColor = {w.color[0], w.color[1], w.color[2]};
    translucent.transmittanceMeasurementDistance = w.fogEnd;
    info.pNext = &translucent;
    info.albedoTexture = nullptr;
    info.emissiveTexture = nullptr;
  }
  // OpenPBR (needs a runtime with remixapi_MaterialOpenPbrEXT): the clear
  // coat, and vehicle glass's transmission.
  static const bool openPbr = envFlag("BEAMPT_OPENPBR", true);
  remixapi_MaterialOpenPbrEXT surface = {};
  surface.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_OPENPBR_EXT;
  surface.baseWeight = 1;
  surface.specularWeight = 1;
  surface.specularColor = {1, 1, 1};
  surface.specularIor = 1.5f;
  surface.coatColor = {1, 1, 1};
  surface.coatIor = 1.5f; // BeamNG's clear coat: F0 0.04
  surface.coatDarkening = 1;
  surface.fuzzColor = {1, 1, 1};
  surface.fuzzRoughness = 0.5f;
  surface.transmissionWeight = 1;
  surface.transmissionDispersionAbbeNumber = 20;
  surface.baseColor = {0.8f, 0.8f, 0.8f};
  HashPath coatWeight(item ? item->coat.weightMap : 0), coatTint(item ? item->coat.tintMap : 0),
      transmission(item ? item->glass.transmissionMap : 0), detailMap(item ? item->detail.map : 0);
  remixapi_MaterialDetailNormalEXT detail = {};
  const bool detailed = item && openPbr && !item->water.enabled && !item->glass.enabled && has(item->detail.map) &&
                        item->detail.repeats > 0 && item->detail.strength > 0;
  if (detailed) {
    detail.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_DETAIL_NORMAL_EXT;
    detail.texture = detailMap.text;
    detail.repeatsPerUnit = item->detail.repeats;
    // BeamNG adds its offsets to the layer's normal, the coat's and the base's alike.
    detail.coatStrength = detail.baseStrength = item->detail.strength;
  }
  remixapi_MaterialInfoTranslucentEXT glass = {};
  const bool coated = item && openPbr && item->coat.weight > 0 && !item->water.enabled;
  if (coated) {
    surface.coatWeight = std::clamp(item->coat.weight, 0.0f, 1.0f);
    surface.coatRoughness = std::clamp(item->coat.roughness, 0.0f, 1.0f);
    if (has(item->coat.weightMap))
      surface.weightTexture = coatWeight.text;
    if (has(item->coat.tintMap))
      surface.tintTexture = coatTint.text;
    // BeamNG's coat shades with the layers' normal (defaultMat.hlsl
    // clearCoat2ndNormalWS): the base's map, for the coat too.
    if (has(item->normal))
      surface.coatNormalTexture = normal.text;
  }
  if (item && item->glass.enabled) {
    glass.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    glass.refractiveIndex = 1.52f;
    glass.transmittanceColor = {0.97f, 0.98f, 0.97f};
    glass.transmittanceMeasurementDistance = 0.01f;
    glass.thinWallThickness_hasvalue = 1;
    glass.thinWallThickness_value = 0.004f; // a pane, 4 mm
    if (openPbr) {
      surface.baseColor = {item->glass.baseColor[0], item->glass.baseColor[1], item->glass.baseColor[2]};
      if (has(item->glass.transmissionMap))
        surface.transmissionTexture = transmission.text;
      surface.pNext = pbr.pNext; // the normal map's encoding
      glass.pNext = &surface;
    } else {
      glass.pNext = const_cast<void *>(pbr.pNext);
    }
    info.pNext = &glass;
    info.albedoTexture = nullptr;
  } else if (coated || detailed) {
    surface.pNext = pbr.pNext;
    if (detailed) {
      detail.pNext = surface.pNext;
      surface.pNext = &detail;
    }
    pbr.pNext = &surface;
  }
  remixapi_MaterialHandle handle = nullptr;
  if (api.CreateMaterial(&info, &handle) != REMIXAPI_ERROR_CODE_SUCCESS) {
    log("assets: CreateMaterial failed (%s)", item ? item->material.name.c_str() : "fallback");
    return nullptr;
  }
  m_materials[hash] = handle;
  return handle;
}

remixapi_MaterialHandle Cache::material(uint64_t hash) const {
  const auto it = m_materials.find(hash);
  return it == m_materials.end() ? nullptr : it->second;
}

void Cache::destroyAll(remixapi_Interface &api) {
  for (auto &kv : m_materials)
    if (kv.second)
      api.DestroyMaterial(kv.second);
  for (auto &kv : m_textures)
    api.DestroyTexture(kv.second);
  m_materials.clear();
  m_textures.clear();
}

} // namespace beampt::assets
