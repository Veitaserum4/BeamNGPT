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
  std::string translucentBlendOp;
  bool doubleSided = false;
  bool vertColor = false;
  bool instanceDiffuse = false; // a stage takes the vehicle's paint colour (instanceDiffuse / colour palette)
  bool version15 = false; // PBR (v1.5) rather than the legacy diffuse/specular model
  // v1.5: Stages[0 .. activeLayers), composited as BeamNG does
  // (defaultMat.hlsl processLayers): layer 0 is the base, each later layer
  // lerps every property toward its own by its opacity. A colour palette map
  // spreads the vehicle's three paints (colour, roughness, metallic, clear
  // coat and its roughness) over the layer by its red, green and blue, its
  // alpha the share left unpainted.
  struct Layer {
    std::string baseColor, normal, roughness, metallic, ao, opacity, emissive, clearCoat, clearCoatRoughness, palette;
    float baseColorFactor[4] = {1, 1, 1, 1};
    float roughnessFactor = -1, metallicFactor = -1; // <0: unset
    float opacityFactor = 1;
    float clearCoatFactor = -1, clearCoatRoughnessFactor = -1; // <0: unset
    float normalStrength = 1;
    float emissiveFactor[3] = {0, 0, 0};
    bool instanceDiffuse = false;
    // A detail normal map (car paint's orange peel): its texture coordinates
    // times detailScale, on the mesh's second set when detailUv is 1; its
    // offsets times detailStrength added to the layer's normal.
    std::string detailNormal;
    float detailScale[2] = {1, 1};
    float detailStrength = 1;
    int detailUv = 0;
  };
  std::vector<Layer> layers;
  bool palette = false; // a layer has a colour palette map
  bool terrain = false;
  float terrainTexSize = 2; // TerrainMaterial: metres per base texture repeat
  // TerrainMaterial (v1.5): each map (base colour, normal, roughness, height)
  // is a base texture covering baseSize metres, plus a macro and a detail
  // texture repeated every macroSize / detailSize metres whose (value x 2 - 1)
  // x strength BeamNG adds to the base (normals: lerps toward), the strength
  // going from [0] near the camera to [1] far over macroDistances /
  // detailDistances (shaders/common/terrain/terrain.h.hlsl calculateStrenth).
  struct TerrainMap {
    std::string base, macro, detail;
    float baseSize = 0, macroSize = 60, detailSize = 2;
    float macroStrength[2] = {0, 0}, detailStrength[2] = {0, 0};
  };
  TerrainMap terrainColor, terrainNormal, terrainRoughness, terrainHeight, terrainAo;
  float detailDistances[4] = {0, 0, 50, 100}, macroDistances[4] = {0, 10, 100, 1000};
  float detailDistAtten[2] = {0, 0}, macroDistAtten[2] = {0, 0};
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
// A texture reference as a virtual path that exists (as written, relative to
// dir, or with the extension BeamNG substitutes: "x.color.png" may be
// "x.color.dds"); empty when there is none.
std::string findTexture(const vfs::FileSystem &fs, const std::string &dir, const std::string &ref);

bool decode(const std::vector<uint8_t> &bytes, const std::string &path, bool srgb, Image &out,
            std::string *error = nullptr);
// Converts any image to RGBA8 (largest mip only), for channel merges.
bool toRgba8(const Image &in, Image &out);
// Writes `alpha`'s first channel into `color`'s alpha (both RGBA8 mip 0; sizes may differ: nearest).
void mergeAlpha(Image &color, const Image &alpha);

} // namespace beampt::materials
