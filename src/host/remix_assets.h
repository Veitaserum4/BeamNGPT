#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <remix/remix_c.h>

#include "level/materials.h"
#include "level/scene.h"
#include "level/terrain.h"
#include "level/vfs.h"

// BeamNG materials as Remix textures and materials, shared by the level and
// the vehicles. Preparation (file reads, decoding) runs on worker threads and
// hands its results on through callbacks, textures before the materials that
// use them; the Cache creates and owns the handles on the render thread.
namespace beampt::assets {

uint64_t fnv(std::string_view s, uint64_t seed = 1469598103934665603ull);

// A vehicle paint (jbeam paints[i]): its colour as linear light, and the
// factors BeamNG multiplies a palette-painted layer's by.
struct Paint {
  float color[3] = {1, 1, 1};
  float metallic = 1, roughness = 1, clearCoat = 1, clearCoatRoughness = 1;
};

struct TextureData {
  uint64_t hash = 0;
  materials::Image image;
};

struct MaterialData {
  uint64_t hash = 0;
  materials::Material material;
  uint64_t albedo = 0, normal = 0, roughness = 0, metallic = 0, emissive = 0; // texture hashes (0: none)
  bool alphaFromAlbedo = false;
  float tint[3] = {1, 1, 1}; // multiplies the albedo (vehicle paint)
  // The material's clear coat (remixapi_MaterialOpenPbrEXT): its weight and
  // roughness, times weightMap's red and tintMap's alpha when given.
  struct Coat {
    float weight = 0, roughness = 0;
    uint64_t weightMap = 0, tintMap = 0;
  } coat;
  // Vehicle glass (an alpha-blended, smooth dielectric): a thin translucent
  // pane whose opaque share (OpenPBR transmission weight, transmissionMap's
  // red: one less the opacity) has baseColor.
  struct Glass {
    bool enabled = false;
    float baseColor[3] = {0, 0, 0};
    uint64_t transmissionMap = 0;
  } glass;
  // A detail normal map (remixapi_MaterialDetailNormalEXT: orange peel),
  // tiled triplanar in object space at repeats per metre, tilting the coat's
  // and the base's normals by strength.
  struct Detail {
    uint64_t map = 0;
    float repeats = 0, strength = 0;
  } detail;
  bool opaque = false; // translucent with no blending (translucentBlendOp None): drawn opaque
  // remixapi_MaterialColorModulationEXT: a texture the colour is multiplied
  // by, at the mesh's coordinates through modulationTransform (rows u and v
  // of (u, v, 1)); terrain layers: the layer's colour across the terrain, its
  // alpha where the layer is.
  uint64_t modulation = 0;
  float modulationTransform[2][3] = {{1, 0, 0}, {0, 1, 0}};
  // remixapi_MaterialBlendModulationEXT (a terrain layer's sheet over the
  // layers below it): the mask at the mesh's coordinates times blendMaskScale.
  uint64_t blendMask = 0;
  float blendMaskScale = 1;
  // Water: a translucent body (refractive index 1.333) whose depth fades to
  // its colour between fogStart and fogEnd metres, as BeamNG's water fog;
  // `normal` its ripples, scrolling (remixapi_MaterialNormalScrollEXT) at
  // these rates in the mesh's coordinates.
  struct Water {
    bool enabled = false;
    float color[3] = {0.05f, 0.15f, 0.2f}; // linear
    float fogStart = 0, fogEnd = 10;
    float scroll[3][2] = {};
  } water;
};

// A body of water's look for the camera inside it (remixapi_CameraMediumEXT).
struct WaterMedium {
  float color[3] = {0.05f, 0.15f, 0.2f};
  float fogEnd = 10;
};

// A terrain layer's materials (opaque: where it is the lowest layer; overlay:
// its sheet over lower layers) and the metres one unit of its mesh's texture
// coordinates spans (its detail maps' repeat).
struct TerrainLayer {
  uint64_t material = 0, overlay = 0;
  float metresPerUv = 2;
};

// Worker thread. Each texture and material is emitted once.
class Preparer {
public:
  Preparer(const vfs::FileSystem &fs, const materials::Library &library, std::function<void(TextureData &&)> onTexture,
           std::function<void(MaterialData &&)> onMaterial, const char *logTag = "assets");
  // A texture by virtual path (srgb: colour data). alphaFrom: a texture whose
  // first channel becomes the alpha. 0 when missing or undecodable.
  uint64_t texture(const std::string &path, bool srgb, const std::string &alphaFrom = {});
  // A material by name (terrain: a TerrainMaterial). salt distinguishes
  // variants of one material (a vehicle's paint); tint multiplies the albedo
  // of materials painted with the vehicle colour. 0 when unknown.
  // paints: the vehicle's three (null: not a vehicle).
  // uvDensity: the mesh's texture coordinates per metre where it uses the
  // material, both sets (null or 0: unknown), for detail maps.
  uint64_t material(const std::string &name, bool terrain, uint64_t salt = 0, const Paint *paints = nullptr,
                    const float *uvDensity = nullptr);
  // A body of water's material, its mesh coordinates in metres over
  // metresPerUv (out); medium: its look from inside.
  uint64_t water(const scene::Water &water, float &metresPerUv, WaterMedium &medium);
  // The sheets at a shore (drawn with their vertices' alpha as coverage):
  // a water's foam (its foamTex, alpha with it), and the dark, glossier
  // film of wet ground.
  uint64_t foam(const scene::Water &water);
  uint64_t wetGround();
  // A terrain's layers (by layer index; see terrainLayers in the .cpp).
  std::vector<TerrainLayer> terrainLayers(const terrain::HeightField &field, const scene::Terrain &placement);
  size_t textureCount() const { return m_textures.size(); }
  size_t materialCount() const { return m_materials.size(); }

private:
  // A v1.5 material's layers and paints composited into one set of maps
  // (BeamNG's processLayers per texel). False when it has no maps to read.
  bool composite(const materials::Material &m, const Paint *paints, MaterialData &item);
  // The first clear-coated layer's detail normal map with a known density.
  void detailNormal(const materials::Material &m, const float *uvDensity, MaterialData &item);
  const vfs::FileSystem &m_fs;
  const materials::Library &m_library;
  std::function<void(TextureData &&)> m_onTexture;
  std::function<void(MaterialData &&)> m_onMaterial;
  std::unordered_set<uint64_t> m_textures, m_materials;
  const char *m_tag;
};

// Render thread.
class Cache {
public:
  void createTexture(remixapi_Interface &api, TextureData &t);
  // A material from prepared data (null: a neutral fallback with this hash).
  remixapi_MaterialHandle createMaterial(remixapi_Interface &api, uint64_t hash, const MaterialData *data);
  remixapi_MaterialHandle material(uint64_t hash) const;
  void storeMaterial(uint64_t hash, remixapi_MaterialHandle handle) { m_materials[hash] = handle; }
  void destroyAll(remixapi_Interface &api);
  size_t textureCount() const { return m_textures.size(); }
  size_t materialCount() const { return m_materials.size(); }

private:
  std::unordered_map<uint64_t, remixapi_TextureHandle> m_textures;
  std::unordered_map<uint64_t, remixapi_MaterialHandle> m_materials;
};

} // namespace beampt::assets
