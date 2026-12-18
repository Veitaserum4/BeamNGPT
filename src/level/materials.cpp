#include "level/materials.h"
#include "level/json.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "bcdec.h"
#include "stb_image.h"

namespace beampt::materials {
namespace {

std::string lower(std::string s) {
  for (char &c : s)
    c = char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  return s;
}

// A material's texture reference as a virtual path that exists: as written,
// relative to the material file, with the extensions BeamNG substitutes.
std::string resolveTexture(const vfs::FileSystem &fs, const std::string &dir, const std::string &ref) {
  if (ref.empty())
    return {};
  const std::string base = vfs::FileSystem::resolve(dir, ref);
  if (fs.exists(base))
    return base;
  const size_t slash = base.find_last_of('/');
  const size_t dot = base.find_last_of('.');
  const std::string stem = dot != std::string::npos && dot > slash ? base.substr(0, dot) : base;
  for (const char *ext : {".dds", ".png", ".jpg", ".tga"}) {
    if (fs.exists(stem + ext))
      return stem + ext;
    if (fs.exists(base + ext))
      return base + ext;
  }
  return {};
}

void floats(const json::Value &v, float *out, int n) {
  if (v.isArray()) {
    for (int i = 0; i < n && size_t(i) < v.size(); ++i)
      out[i] = float(v[size_t(i)].asNumber(out[i]));
  } else if (v.isString()) {
    const char *s = v.string.c_str();
    for (int i = 0; i < n; ++i) {
      char *stop = nullptr;
      const float f = std::strtof(s, &stop);
      if (stop == s)
        break;
      out[i] = f;
      s = stop;
    }
  }
}

} // namespace

void Library::load(const vfs::FileSystem &fs, const std::vector<std::string> &dirs) {
  for (const auto &dir : dirs) {
    for (const auto &file : fs.list(dir, "materials.json")) {
      std::string text;
      if (!fs.readText(file, text))
        continue;
      json::Value root;
      std::string err;
      if (!json::parse(text, root, &err)) {
        errors.push_back(file + ": " + err);
        continue;
      }
      ++m_files;
      const std::string fileDir = vfs::FileSystem::directory(file);
      for (const auto &kv : root.object) {
        const json::Value &m = kv.second;
        const std::string cls = m["class"].asString();
        Material mat;
        mat.name = m["name"].asString(kv.first);
        if (cls == "TerrainMaterial") {
          mat.terrain = true;
          mat.version15 = m["version"].asNumber(0) >= 1.5 || !m["baseColorBaseTex"].isNull();
          mat.baseColor = resolveTexture(fs, fileDir,
                                         m["baseColorBaseTex"].asString(m["diffuseMap"].asString()));
          mat.normal = resolveTexture(fs, fileDir, m["normalBaseTex"].asString(m["normalMap"].asString()));
          mat.roughness = resolveTexture(fs, fileDir, m["roughnessBaseTex"].asString());
          mat.ao = resolveTexture(fs, fileDir, m["aoBaseTex"].asString());
          mat.terrainTexSize = float(m["baseColorBaseTexSize"].asNumber(m["diffuseSize"].asNumber(2)));
          // [near, far] pairs (a number in older files: both).
          auto pair = [&](const std::string &key, float fallback, float out[2]) {
            const json::Value &v = m[key];
            out[0] = out[1] = fallback;
            if (v.isNull())
              return;
            if (v.size()) {
              out[0] = float(v[0].asNumber(fallback));
              out[1] = v.size() > 1 ? float(v[1].asNumber(out[0])) : out[0];
            } else {
              out[0] = out[1] = float(v.asNumber(fallback));
            }
          };
          auto size = [&](const std::string &key, float fallback) {
            const float v = float(m[key].asNumber(fallback));
            return v > 0 ? v : fallback;
          };
          auto map = [&](const std::string &prefix, Material::TerrainMap &out, float detailStrength) {
            out.base = resolveTexture(fs, fileDir, m[prefix + "BaseTex"].asString());
            out.macro = resolveTexture(fs, fileDir, m[prefix + "MacroTex"].asString());
            out.detail = resolveTexture(fs, fileDir, m[prefix + "DetailTex"].asString());
            out.baseSize = size(prefix + "BaseTexSize", 0);
            out.macroSize = size(prefix + "MacroTexSize", 60);
            out.detailSize = size(prefix + "DetailTexSize", 2);
            pair(prefix + "MacroStrength", 0.3f, out.macroStrength);
            pair(prefix + "DetailStrength", detailStrength, out.detailStrength);
            for (float *s : {out.macroStrength, out.detailStrength})
              for (int i = 0; i < 2; ++i)
                s[i] = std::clamp(s[i], 0.0f, 1.0f);
          };
          map("baseColor", mat.terrainColor, 0.5f);
          map("normal", mat.terrainNormal, 0.5f);
          map("roughness", mat.terrainRoughness, 0.3f);
          map("height", mat.terrainHeight, 0.5f);
          map("ao", mat.terrainAo, 1.0f); // Torque's detail strength unset: 1
          if (mat.terrainColor.base.empty()) { // before v1.5: diffuse, detail and macro maps
            mat.terrainColor.base = mat.baseColor;
            mat.terrainColor.baseSize = mat.terrainTexSize;
            mat.terrainColor.detail = resolveTexture(fs, fileDir, m["detailMap"].asString());
            mat.terrainColor.detailSize = size("detailSize", 2);
            pair("detailStrength", 0.5f, mat.terrainColor.detailStrength);
            mat.terrainColor.macro = resolveTexture(fs, fileDir, m["macroMap"].asString());
            mat.terrainColor.macroSize = size("macroSize", 60);
            pair("macroStrength", 0.3f, mat.terrainColor.macroStrength);
            const float detailDistance = float(m["detailDistance"].asNumber(50));
            mat.detailDistances[2] = detailDistance * 0.5f;
            mat.detailDistances[3] = detailDistance;
          }
          auto four = [&](const char *key, float out[4]) {
            const json::Value &v = m[key];
            if (v.size() >= 4)
              for (int i = 0; i < 4; ++i)
                out[i] = float(v[i].asNumber(out[i]));
          };
          four("detailDistances", mat.detailDistances);
          four("macroDistances", mat.macroDistances);
          float atten[2];
          pair("detailDistAtten", 0, atten);
          std::copy_n(atten, 2, mat.detailDistAtten);
          pair("macroDistAtten", 0, atten);
          std::copy_n(atten, 2, mat.macroDistAtten);
          const size_t index = m_materials.size();
          m_materials.push_back(std::move(mat));
          for (const auto &key : {m["internalName"].asString(), m["name"].asString(), kv.first})
            if (!key.empty())
              m_terrain[lower(key)] = index;
          continue;
        }
        if (cls != "Material" && cls != "material")
          continue;
        const json::Value &s = m["Stages"][0];
        mat.version15 = m["version"].asNumber(0) >= 1.5;
        auto tex = [&](std::initializer_list<const char *> keys) {
          for (const char *k : keys)
            if (const std::string ref = s[k].asString(); !ref.empty())
              return resolveTexture(fs, fileDir, ref);
          return std::string{};
        };
        mat.baseColor = tex({"baseColorMap", "colorMap", "diffuseMap"});
        mat.normal = tex({"normalMap"});
        mat.roughness = tex({"roughnessMap"});
        mat.metallic = tex({"metallicMap"});
        mat.ao = tex({"ambientOcclusionMap"});
        mat.opacity = tex({"opacityMap"});
        mat.emissive = tex({"emissiveMap", "glowMap"});
        floats(s["baseColorFactor"].isNull() ? s["diffuseColor"] : s["baseColorFactor"], mat.baseColorFactor, 4);
        if (!s["opacityFactor"].isNull())
          mat.baseColorFactor[3] *= float(s["opacityFactor"].asNumber(1));
        mat.roughnessFactor = float(s["roughnessFactor"].asNumber(-1));
        mat.metallicFactor = float(s["metallicFactor"].asNumber(-1));
        floats(s["emissiveFactor"], mat.emissiveFactor, 3);
        mat.vertColor = s["vertColor"].asBool(false);
        for (const auto &stage : m["Stages"].array)
          if (stage["instanceDiffuse"].asBool(false) || !stage["colorPaletteMap"].isNull())
            mat.instanceDiffuse = true;
        if (mat.version15) {
          const size_t active = size_t(std::clamp(int(m["activeLayers"].asNumber(1)), 1, 4));
          for (size_t i = 0; i < active && i < m["Stages"].size(); ++i) {
            const json::Value &st = m["Stages"][i];
            Material::Layer l;
            auto map = [&](std::initializer_list<const char *> keys) {
              for (const char *k : keys)
                if (const std::string ref = st[k].asString(); !ref.empty())
                  return resolveTexture(fs, fileDir, ref);
              return std::string{};
            };
            l.baseColor = map({"baseColorMap", "colorMap"});
            l.normal = map({"normalMap"});
            l.roughness = map({"roughnessMap"});
            l.metallic = map({"metallicMap"});
            l.ao = map({"ambientOcclusionMap"});
            l.opacity = map({"opacityMap"});
            l.emissive = map({"emissiveMap"});
            l.clearCoat = map({"clearCoatMap"});
            l.clearCoatRoughness = map({"clearCoatRoughnessMap"});
            l.palette = map({"colorPaletteMap"});
            floats(st["baseColorFactor"], l.baseColorFactor, 4);
            l.opacityFactor = float(st["opacityFactor"].asNumber(1));
            l.roughnessFactor = float(st["roughnessFactor"].asNumber(-1));
            l.metallicFactor = float(st["metallicFactor"].asNumber(-1));
            l.clearCoatFactor = float(st["clearCoatFactor"].asNumber(-1));
            l.clearCoatRoughnessFactor = float(st["clearCoatRoughnessFactor"].asNumber(-1));
            l.normalStrength = float(st["normalMapStrength"].asNumber(1));
            floats(st["emissiveFactor"], l.emissiveFactor, 3);
            l.instanceDiffuse = st["instanceDiffuse"].asBool(false);
            l.detailNormal = map({"detailNormalMap"});
            floats(st["detailScale"], l.detailScale, 2);
            l.detailStrength = float(st["detailNormalMapStrength"].asNumber(1));
            l.detailUv = int(st["normalDetailMapUseUV"].asNumber(0));
            mat.palette = mat.palette || !l.palette.empty();
            mat.layers.push_back(std::move(l));
          }
        }
        mat.alphaTest = m["alphaTest"].asBool(false);
        mat.alphaRef = int(m["alphaRef"].asNumber(127));
        mat.translucent = m["translucent"].asBool(false);
        mat.translucentBlendOp = m["translucentBlendOp"].asString();
        mat.doubleSided = m["doubleSided"].asBool(false);
        const size_t index = m_materials.size();
        const std::string mapTo = m["mapTo"].asString();
        m_materials.push_back(std::move(mat));
        if (!mapTo.empty() && mapTo != "unmapped_mat")
          m_byMapTo[lower(mapTo)] = index;
        m_byName[lower(m_materials[index].name)] = index;
        m_byName[lower(kv.first)] = index;
      }
    }
  }
}

const Material *Library::find(const std::string &name) const {
  const std::string k = lower(name);
  if (auto it = m_byMapTo.find(k); it != m_byMapTo.end())
    return &m_materials[it->second];
  if (auto it = m_byName.find(k); it != m_byName.end())
    return &m_materials[it->second];
  // Exporters append "-material" to symbols.
  if (k.size() > 9 && k.compare(k.size() - 9, 9, "-material") == 0)
    return find(name.substr(0, name.size() - 9));
  return nullptr;
}

const Material *Library::findTerrain(const std::string &name) const {
  const auto it = m_terrain.find(lower(name));
  return it == m_terrain.end() ? nullptr : &m_materials[it->second];
}

namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
  return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}

enum class Dds { Unknown, BC1, BC2, BC3, BC4, BC5, BC6H, BC7, RGBA8, BGRA8, BGRX8 };

void markAlpha(Image &img) {
  img.hasAlpha = false;
  const size_t n = size_t(img.width) * img.height;
  for (size_t i = 0; i < n && 4 * i + 3 < img.data.size(); ++i)
    if (img.data[4 * i + 3] != 255) {
      img.hasAlpha = true;
      return;
    }
}

bool decodeDds(const std::vector<uint8_t> &b, bool srgbHint, Image &out, std::string *error) {
  auto fail = [&](const char *what) {
    if (error)
      *error = what;
    return false;
  };
  if (b.size() < 128 || std::memcmp(b.data(), "DDS ", 4) != 0)
    return fail("not a DDS");
  auto u32 = [&](size_t at) {
    uint32_t v;
    std::memcpy(&v, &b[at], 4);
    return v;
  };
  const uint32_t height = u32(12), width = u32(16), mipCount = std::max<uint32_t>(1, u32(28));
  const uint32_t pfFlags = u32(80), four = u32(84), bits = u32(88), rMask = u32(92);
  const uint32_t caps2 = u32(112);
  size_t offset = 128;
  Dds fmt = Dds::Unknown;
  bool srgb = srgbHint;
  if (caps2 & 0x200)
    return fail("cubemap DDS");
  if (four == fourcc('D', 'X', '1', '0')) {
    if (b.size() < 148)
      return fail("truncated DX10 header");
    const uint32_t dxgi = u32(128);
    const uint32_t dim = u32(132), arraySize = u32(140);
    if (dim != 3 || arraySize > 1)
      return fail("not a 2D DDS");
    offset = 148;
    switch (dxgi) {
    case 70: case 71: fmt = Dds::BC1; srgb = false; break;
    case 72: fmt = Dds::BC1; srgb = true; break;
    case 73: case 74: fmt = Dds::BC2; break;
    case 75: fmt = Dds::BC2; break;
    case 76: case 77: fmt = Dds::BC3; srgb = false; break;
    case 78: fmt = Dds::BC3; srgb = true; break;
    case 79: case 80: case 81: fmt = Dds::BC4; break;
    case 82: case 83: case 84: fmt = Dds::BC5; break;
    case 94: case 95: case 96: fmt = Dds::BC6H; break;
    case 97: case 98: fmt = Dds::BC7; srgb = false; break;
    case 99: fmt = Dds::BC7; srgb = true; break;
    case 28: fmt = Dds::RGBA8; srgb = false; break;
    case 29: fmt = Dds::RGBA8; srgb = true; break;
    case 87: fmt = Dds::BGRA8; srgb = false; break;
    case 91: fmt = Dds::BGRA8; srgb = true; break;
    case 88: fmt = Dds::BGRX8; break;
    default: return fail("unsupported DXGI format");
    }
  } else if (pfFlags & 0x4) {
    switch (four) {
    case fourcc('D', 'X', 'T', '1'): fmt = Dds::BC1; break;
    case fourcc('D', 'X', 'T', '2'): case fourcc('D', 'X', 'T', '3'): fmt = Dds::BC2; break;
    case fourcc('D', 'X', 'T', '4'): case fourcc('D', 'X', 'T', '5'): fmt = Dds::BC3; break;
    case fourcc('A', 'T', 'I', '1'): case fourcc('B', 'C', '4', 'U'): case fourcc('B', 'C', '4', 'S'): fmt = Dds::BC4; break;
    case fourcc('A', 'T', 'I', '2'): case fourcc('B', 'C', '5', 'U'): case fourcc('B', 'C', '5', 'S'): fmt = Dds::BC5; break;
    default: return fail("unsupported DDS fourcc");
    }
  } else if ((pfFlags & 0x40) && bits == 32) {
    fmt = rMask == 0x000000FF ? Dds::RGBA8 : Dds::BGRA8;
    if (!(pfFlags & 0x1))
      fmt = rMask == 0x000000FF ? Dds::RGBA8 : Dds::BGRX8;
  } else {
    return fail("unsupported DDS pixel format");
  }
  if (width == 0 || height == 0 || width > 16384 || height > 16384)
    return fail("bad DDS size");
  const bool block = fmt != Dds::RGBA8 && fmt != Dds::BGRA8 && fmt != Dds::BGRX8;
  const uint32_t blockBytes = (fmt == Dds::BC1 || fmt == Dds::BC4) ? 8 : 16;
  auto levelSize = [&](uint32_t w, uint32_t h) -> size_t {
    if (block)
      return size_t((w + 3) / 4) * ((h + 3) / 4) * blockBytes;
    return size_t(w) * h * 4;
  };
  // Mips: keep only complete ones; block formats stop at 4x4 for simplicity
  // of the pass-through path (the runtime does not need the tiny levels).
  uint32_t mips = 0;
  {
    size_t at = offset;
    uint32_t w = width, h = height;
    for (uint32_t i = 0; i < mipCount; ++i) {
      const size_t s = levelSize(w, h);
      if (at + s > b.size())
        break;
      at += s;
      ++mips;
      if (w == 1 && h == 1)
        break;
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
    }
  }
  if (mips == 0)
    return fail("truncated DDS data");
  out = Image{};
  out.width = width;
  out.height = height;
  // Pass-through formats the runtime accepts (dimensions multiple of 4).
  const bool passable = (fmt == Dds::BC1 || fmt == Dds::BC3 || fmt == Dds::BC5 || fmt == Dds::BC7) &&
                        width % 4 == 0 && height % 4 == 0;
  if (passable) {
    uint32_t keep = 0;
    size_t bytes = 0;
    uint32_t w = width, h = height;
    for (uint32_t i = 0; i < mips && w >= 4 && h >= 4 && w % 4 == 0 && h % 4 == 0; ++i) {
      bytes += levelSize(w, h);
      ++keep;
      w /= 2;
      h /= 2;
    }
    out.mips = keep;
    out.data.assign(b.begin() + std::ptrdiff_t(offset), b.begin() + std::ptrdiff_t(offset + bytes));
    switch (fmt) {
    case Dds::BC1: out.format = srgb ? Format::BC1_SRGB : Format::BC1; break;
    case Dds::BC3: out.format = srgb ? Format::BC3_SRGB : Format::BC3; break;
    case Dds::BC5: out.format = Format::BC5; break;
    default: out.format = srgb ? Format::BC7_SRGB : Format::BC7; break;
    }
    out.hasAlpha = fmt == Dds::BC3 || fmt == Dds::BC7; // unknown without decoding: assume possible
    return true;
  }
  // Decode the top level to RGBA8; the runtime generates the mips.
  out.mips = 1;
  out.format = srgb ? Format::RGBA8_SRGB : Format::RGBA8;
  out.data.assign(size_t(width) * height * 4, 255);
  const uint8_t *src = &b[offset];
  if (!block) {
    for (size_t i = 0; i < size_t(width) * height; ++i) {
      const uint8_t *p = src + 4 * i;
      uint8_t *d = &out.data[4 * i];
      if (fmt == Dds::RGBA8) {
        std::memcpy(d, p, 4);
      } else {
        d[0] = p[2];
        d[1] = p[1];
        d[2] = p[0];
        d[3] = fmt == Dds::BGRX8 ? 255 : p[3];
      }
    }
    markAlpha(out);
    return true;
  }
  const uint32_t bw = (width + 3) / 4, bh = (height + 3) / 4;
  uint8_t tile[4 * 4 * 4];
  float tileF[4 * 4 * 3];
  for (uint32_t by = 0; by < bh; ++by) {
    for (uint32_t bx = 0; bx < bw; ++bx) {
      const uint8_t *blk = src + (size_t(by) * bw + bx) * blockBytes;
      std::memset(tile, 255, sizeof(tile));
      switch (fmt) {
      case Dds::BC1: bcdec_bc1(blk, tile, 16); break;
      case Dds::BC2: bcdec_bc2(blk, tile, 16); break;
      case Dds::BC3: bcdec_bc3(blk, tile, 16); break;
      case Dds::BC7: bcdec_bc7(blk, tile, 16); break;
      case Dds::BC4: {
        uint8_t r[16];
        bcdec_bc4(blk, r, 4);
        for (int i = 0; i < 16; ++i)
          tile[i * 4] = tile[i * 4 + 1] = tile[i * 4 + 2] = r[i];
        break;
      }
      case Dds::BC5: {
        uint8_t rg[32];
        bcdec_bc5(blk, rg, 8);
        for (int i = 0; i < 16; ++i) {
          tile[i * 4] = rg[i * 2];
          tile[i * 4 + 1] = rg[i * 2 + 1];
          tile[i * 4 + 2] = 255;
        }
        break;
      }
      case Dds::BC6H: {
        bcdec_bc6h_float(blk, tileF, 12, 0);
        for (int i = 0; i < 16; ++i)
          for (int c = 0; c < 3; ++c) {
            // Reinhard into display range: HDR sources are rare (sky, emissive).
            const float v = tileF[i * 3 + c];
            tile[i * 4 + c] = uint8_t(std::clamp(v / (1 + v), 0.0f, 1.0f) * 255.0f + 0.5f);
          }
        break;
      }
      default: break;
      }
      for (uint32_t y = 0; y < 4; ++y) {
        const uint32_t py = by * 4 + y;
        if (py >= height)
          break;
        for (uint32_t x = 0; x < 4; ++x) {
          const uint32_t px = bx * 4 + x;
          if (px >= width)
            break;
          std::memcpy(&out.data[(size_t(py) * width + px) * 4], &tile[(y * 4 + x) * 4], 4);
        }
      }
    }
  }
  markAlpha(out);
  return true;
}

} // namespace

bool decode(const std::vector<uint8_t> &bytes, const std::string &path, bool srgb, Image &out, std::string *error) {
  if (bytes.size() >= 4 && std::memcmp(bytes.data(), "DDS ", 4) == 0)
    return decodeDds(bytes, srgb, out, error);
  int w = 0, h = 0, n = 0;
  stbi_uc *pixels = stbi_load_from_memory(bytes.data(), int(bytes.size()), &w, &h, &n, 4);
  if (!pixels) {
    if (error)
      *error = std::string("image decode failed: ") + stbi_failure_reason() + " (" + path + ")";
    return false;
  }
  out = Image{};
  out.width = uint32_t(w);
  out.height = uint32_t(h);
  out.mips = 1;
  out.format = srgb ? Format::RGBA8_SRGB : Format::RGBA8;
  out.data.assign(pixels, pixels + size_t(w) * h * 4);
  stbi_image_free(pixels);
  markAlpha(out);
  return true;
}

bool toRgba8(const Image &in, Image &out) {
  if (in.format == Format::RGBA8 || in.format == Format::RGBA8_SRGB) {
    out = in;
    out.mips = 1;
    out.data.resize(size_t(in.width) * in.height * 4);
    return true;
  }
  out = Image{};
  out.width = in.width;
  out.height = in.height;
  out.mips = 1;
  const bool srgb = in.format == Format::BC1_SRGB || in.format == Format::BC3_SRGB || in.format == Format::BC7_SRGB;
  out.format = srgb ? Format::RGBA8_SRGB : Format::RGBA8;
  out.data.assign(size_t(in.width) * in.height * 4, 255);
  const bool small = in.format == Format::BC1 || in.format == Format::BC1_SRGB;
  const uint32_t blockBytes = small ? 8 : 16;
  const uint32_t bw = (in.width + 3) / 4, bh = (in.height + 3) / 4;
  if (in.data.size() < size_t(bw) * bh * blockBytes)
    return false;
  uint8_t tile[64];
  for (uint32_t by = 0; by < bh; ++by)
    for (uint32_t bx = 0; bx < bw; ++bx) {
      const uint8_t *blk = &in.data[(size_t(by) * bw + bx) * blockBytes];
      std::memset(tile, 255, sizeof(tile));
      switch (in.format) {
      case Format::BC1: case Format::BC1_SRGB: bcdec_bc1(blk, tile, 16); break;
      case Format::BC3: case Format::BC3_SRGB: bcdec_bc3(blk, tile, 16); break;
      case Format::BC7: case Format::BC7_SRGB: bcdec_bc7(blk, tile, 16); break;
      case Format::BC5: {
        uint8_t rg[32];
        bcdec_bc5(blk, rg, 8);
        for (int i = 0; i < 16; ++i) {
          tile[i * 4] = rg[i * 2];
          tile[i * 4 + 1] = rg[i * 2 + 1];
        }
        break;
      }
      default: break;
      }
      for (uint32_t y = 0; y < 4 && by * 4 + y < in.height; ++y)
        for (uint32_t x = 0; x < 4 && bx * 4 + x < in.width; ++x)
          std::memcpy(&out.data[(size_t(by * 4 + y) * in.width + bx * 4 + x) * 4], &tile[(y * 4 + x) * 4], 4);
    }
  markAlpha(out);
  return true;
}

void mergeAlpha(Image &color, const Image &alpha) {
  if (alpha.width == 0 || alpha.height == 0)
    return;
  for (uint32_t y = 0; y < color.height; ++y)
    for (uint32_t x = 0; x < color.width; ++x) {
      const uint32_t ax = uint32_t(uint64_t(x) * alpha.width / color.width);
      const uint32_t ay = uint32_t(uint64_t(y) * alpha.height / color.height);
      color.data[(size_t(y) * color.width + x) * 4 + 3] = alpha.data[(size_t(ay) * alpha.width + ax) * 4];
    }
  markAlpha(color);
}

std::string findTexture(const vfs::FileSystem &fs, const std::string &dir, const std::string &ref) {
  return resolveTexture(fs, dir, ref);
}

} // namespace beampt::materials
