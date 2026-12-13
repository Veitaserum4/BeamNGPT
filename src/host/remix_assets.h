#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <remix/remix_c.h>

#include "level/materials.h"
#include "level/vfs.h"

// BeamNG materials as Remix textures and materials, shared by the level and
// the vehicles. Preparation (file reads, decoding) runs on worker threads and
// hands its results on through callbacks, textures before the materials that
// use them; the Cache creates and owns the handles on the render thread.
namespace beampt::assets {

uint64_t fnv(std::string_view s, uint64_t seed = 1469598103934665603ull);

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
  uint64_t material(const std::string &name, bool terrain, uint64_t salt = 0, const float *paint = nullptr);
  size_t textureCount() const { return m_textures.size(); }
  size_t materialCount() const { return m_materials.size(); }

private:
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
