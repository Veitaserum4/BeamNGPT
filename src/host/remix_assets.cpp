#include "host/remix_assets.h"
#include "host/log.h"

#include <remix/remix_native_ext.h>

#include <algorithm>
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

uint64_t Preparer::material(const std::string &name, bool terrain, uint64_t salt, const float *paint) {
  const materials::Material *m = terrain ? m_library.findTerrain(name) : m_library.find(name);
  if (!m)
    return 0;
  const bool painted = paint && m->instanceDiffuse;
  const uint64_t hash = fnv(m->name, (terrain ? 0x54455252ull : 0x4D4154ull) ^ (painted ? salt : 0));
  if (m_materials.count(hash))
    return hash;
  m_materials.insert(hash);
  MaterialData item;
  item.hash = hash;
  item.material = *m;
  if (painted)
    for (int i = 0; i < 3; ++i)
      item.tint[i] = paint[i];
  // An opacity map becomes the albedo's alpha (Remix tests albedo alpha).
  const bool cutout = !m->opacity.empty() && (m->alphaTest || m->translucent);
  item.albedo = texture(m->baseColor, true, cutout ? m->opacity : std::string{});
  item.alphaFromAlbedo = cutout;
  item.normal = texture(m->normal, false);
  item.roughness = texture(m->roughness, false);
  item.metallic = texture(m->metallic, false);
  item.emissive = texture(m->emissive, true);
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
    opaque.opacityConstant = m.baseColorFactor[3];
    if (m.roughnessFactor >= 0)
      opaque.roughnessConstant = m.roughnessFactor;
    if (m.metallicFactor >= 0)
      opaque.metallicConstant = m.metallicFactor;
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
    if (m.alphaTest || item->alphaFromAlbedo) {
      opaque.alphaTestType = 6; // greater or equal
      opaque.alphaReferenceValue = uint8_t(std::clamp(m.alphaTest ? m.alphaRef : 64, 1, 255));
    }
  }
  opaque.pNext = &pbr;
  info.pNext = &opaque;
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
