#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "level/vfs.h"

// BeamNG Material / TerrainMaterial definitions (*.materials.json) and their
// textures. CPU only: the Remix side turns these into handles.
namespace beampt::materials {

struct Material {
  std::string name;
  // Texture virtual paths (empty: none). Stage 0 only for now.
  std::string baseColor, normal, roughness, metallic, ao, opacity, emissive;
  float baseColorFactor[4] = {1, 1, 1, 1};
  float roughnessFactor = -1; // <0: unset
  float metallicFactor = -1;
  float emissiveFactor[3] = {0, 0, 0};
  bool alphaTest = false;
  int alphaRef = 127;
  bool translucent = false;
  bool doubleSided = false;
  bool vertColor = false;
  bool instanceDiffuse = false; // a stage takes the vehicle's paint colour (instanceDiffuse / colour palette)
  bool version15 = false; // PBR (v1.5) rather than the legacy diffuse/specular model
  bool terrain = false;
  float terrainTexSize = 2; // TerrainMaterial: metres per base texture repeat
};

class Library {
public:
  // Reads every *.materials.json under the given directories (in order;
  // later definitions override earlier ones, so pass the level last).
  void load(const vfs::FileSystem &fs, const std::vector<std::string> &dirs);
  // By DAE material name: mapTo first, then name. Null when unknown.
  const Material *find(const std::string &name) const;
  // TerrainMaterial by internalName / name (case-insensitive).
  const Material *findTerrain(const std::string &name) const;
  size_t size() const { return m_materials.size(); }
  size_t fileCount() const { return m_files; }
  std::vector<std::string> errors;

private:
  std::vector<Material> m_materials;
  std::unordered_map<std::string, size_t> m_byMapTo, m_byName, m_terrain;
  size_t m_files = 0;
};

// GPU-ready image data: block-compressed formats pass through, others are
// decoded to RGBA8.
enum class Format : uint8_t { RGBA8, RGBA8_SRGB, BC1, BC1_SRGB, BC3, BC3_SRGB, BC5, BC7, BC7_SRGB };
struct Image {
  uint32_t width = 0, height = 0, mips = 0;
  Format format = Format::RGBA8;
  std::vector<uint8_t> data; // all mips, largest first
  bool hasAlpha = false;     // any texel alpha < 255 (only known for RGBA8)
};

// Decodes a DDS / PNG / JPG / TGA file. srgb: colour data (base colour,
// emissive) rather than linear data. False on unsupported content.
bool decode(const std::vector<uint8_t> &bytes, const std::string &path, bool srgb, Image &out,
            std::string *error = nullptr);
// Converts any image to RGBA8 (largest mip only), for channel merges.
bool toRgba8(const Image &in, Image &out);
// Writes `alpha`'s first channel into `color`'s alpha (both RGBA8 mip 0; sizes may differ: nearest).
void mergeAlpha(Image &color, const Image &alpha);

} // namespace beampt::materials
