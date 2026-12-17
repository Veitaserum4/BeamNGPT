#include "host/level_world.h"
#include "host/log.h"
#include "host/remix_assets.h"
#include "host/sky.h"

#include <windows.h>

#include <remix/remix_native_ext.h>
#include <remix/remix_sky_ext.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "level/materials.h"
#include "level/scene.h"
#include "level/shape.h"
#include "level/terrain.h"
#include "level/vfs.h"

namespace beampt::world {
namespace {

using assets::fnv;
using TextureItem = assets::TextureData;
using MaterialItem = assets::MaterialData;

struct MeshItem {
  uint64_t hash;
  std::vector<mesh::Surface> surfaces;
  std::vector<uint64_t> materialHashes; // per surface (0: fallback)
  std::vector<scene::Transform> instances;
  bool doubleSided = true;
  // A terrain layer's sheets over the layers below (terrain::Chunk::overlays):
  // blended by their coverage, as SourcePT draws a displacement's second layer.
  bool terrainOverlay = false;
};
struct SunItem {
  float direction[3], radiance[3];
};
using Item = std::variant<TextureItem, MaterialItem, MeshItem, SunItem>;

struct Shared {
  std::mutex lock;
  std::deque<Item> queue;
  std::string status = "no level";
  bool done = false;
  bool sunValid = false;
  float sunDirection[3] = {0, 0, -1}, sunRadiance[3] = {0, 0, 0};
  bool spawnValid = false;
  float spawn[3] = {};
};

std::string g_installDir;
std::atomic<uint64_t> g_generation{0};
std::mutex g_requestLock;
std::shared_ptr<Shared> g_current; // the level being loaded / shown
std::string g_currentDir;
bool g_rebuild = false; // render thread: the runtime restarted; re-read the current level

// Render-thread state (handles of the shown level).
struct Live {
  std::shared_ptr<Shared> shared;
  assets::Cache cache;
  std::vector<remixapi_MeshHandle> meshes;
  std::vector<uint64_t> instances; // scene instances (AddSceneInstancesEXT)
  remixapi_LightHandle sunLight = nullptr;
  remixapi_MaterialHandle fallback = nullptr;
  uint64_t triangles = 0;
};
Live g_live;
// Counts for status(), which runs on other threads.
std::atomic<size_t> g_liveTextures{0}, g_liveMaterials{0}, g_liveMeshes{0}, g_liveInstances{0};
std::atomic<uint64_t> g_liveTriangles{0};

// The runtime's retained scene instances (named exports of remix.dll).
template <class Fn> Fn sceneFunction(const char *name) {
  HMODULE remix = GetModuleHandleW(L"remix.dll");
  return remix ? reinterpret_cast<Fn>(GetProcAddress(remix, name)) : nullptr;
}

bool cancelled(uint64_t generation) { return g_generation.load() != generation; }

void push(Shared &s, Item item) {
  std::lock_guard<std::mutex> guard(s.lock);
  s.queue.push_back(std::move(item));
}

void setStatus(Shared &s, std::string text) {
  {
    std::lock_guard<std::mutex> guard(s.lock);
    s.status = text;
  }
  log("world: %s", text.c_str());
}

// Reads a level and queues everything it draws. Worker thread.
void loadWorker(std::shared_ptr<Shared> shared, std::string levelDir, uint64_t generation) {
  const auto t0 = std::chrono::steady_clock::now();
  auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
  vfs::FileSystem fs;
  if (!fs.mountInstall(g_installDir)) {
    setStatus(*shared, "BeamNG install not found: " + g_installDir);
    return;
  }
  // The user folder's unpacked mods override packed content.
  if (const char *local = std::getenv("LOCALAPPDATA"))
    fs.mountLoose(std::string(local) + "/BeamNG/BeamNG.drive/current");
  scene::Level level;
  std::string error;
  if (!scene::loadLevel(fs, levelDir, level, &error)) {
    setStatus(*shared, "level " + levelDir + ": " + error);
    return;
  }
  setStatus(*shared, "level " + level.name + ": " + std::to_string(level.statics.size()) + " statics, " +
                         std::to_string(level.terrains.size()) + " terrains; reading materials");
  materials::Library library;
  library.load(fs, {"/art/", "/assets/", "/core/", level.dir});
  for (size_t i = 0; i < library.errors.size() && i < 10; ++i)
    log("world: material file error %s", library.errors[i].c_str());

  if (level.sun.present) {
    SunItem sun;
    const float az = level.sun.azimuth * 3.14159265f / 180, el = level.sun.elevation * 3.14159265f / 180;
    // Azimuth from +Y (north) toward +X (east); the light travels away from the sun.
    sun.direction[0] = -std::sin(az) * std::cos(el);
    sun.direction[1] = -std::cos(az) * std::cos(el);
    sun.direction[2] = -std::sin(el);
    const float scale = 4.0f * level.sun.brightness;
    for (int i = 0; i < 3; ++i)
      sun.radiance[i] = level.sun.color[i] * scale;
    {
      std::lock_guard<std::mutex> guard(shared->lock);
      shared->sunValid = true;
      std::memcpy(shared->sunDirection, sun.direction, sizeof(sun.direction));
      std::memcpy(shared->sunRadiance, sun.radiance, sizeof(sun.radiance));
    }
    push(*shared, sun);
  }
  if (!level.spawns.empty()) {
    std::lock_guard<std::mutex> guard(shared->lock);
    shared->spawnValid = true;
    std::memcpy(shared->spawn, level.spawns[0].position, sizeof(shared->spawn));
  }

  // Textures and materials, each queued once before the first mesh using it.
  assets::Preparer preparer(
      fs, library, [&](TextureItem &&t) { push(*shared, std::move(t)); },
      [&](MaterialItem &&m) { push(*shared, std::move(m)); }, "world");
  auto material = [&](const std::string &name, bool terrainMaterial) {
    return preparer.material(name, terrainMaterial);
  };

  // Terrain: one mesh per chunk, UVs in the material's texture repeats.
  uint32_t chunkIndex = 0;
  for (const auto &t : level.terrains) {
    if (cancelled(generation))
      return;
    std::vector<uint8_t> bytes;
    terrain::HeightField field;
    if (!fs.read(t.file, bytes) || !terrain::parse(bytes, field, &error)) {
      log("world: terrain %s: %s", t.file.c_str(), error.c_str());
      continue;
    }
    // Simplified to within BEAMPT_TERRAIN_ERROR metres (0: every sample).
    static const float terrainError = [] {
      char v[16];
      return GetEnvironmentVariableA("BEAMPT_TERRAIN_ERROR", v, sizeof(v)) ? float(std::atof(v)) : 0.02f;
    }();
    const auto started = std::chrono::steady_clock::now();
    // Layers blended as BeamNG blends them (BEAMPT_TERRAIN_BLEND=0: a layer a
    // triangle).
    static const bool blend = [] {
      char v[8];
      return !(GetEnvironmentVariableA("BEAMPT_TERRAIN_BLEND", v, sizeof(v)) && v[0] == '0');
    }();
    auto chunks = terrain::build(field, t, 64, 1, terrainError, blend);
    size_t terrainTriangles = 0, overlayTriangles = 0;
    for (const auto &chunk : chunks) {
      for (const auto &surface : chunk.surfaces)
        terrainTriangles += surface.indices.size() / 3;
      for (const auto &surface : chunk.overlays)
        overlayTriangles += surface.indices.size() / 3;
    }
    log("world: terrain %s: %u samples a side, %zu triangles in %zu chunks, %zu in layer sheets (error %.3f m, "
        "%.0f ms)",
        t.file.c_str(), field.size, terrainTriangles, chunks.size(), overlayTriangles, terrainError,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    // The layers' materials (textures baked from their detail maps).
    std::unordered_map<std::string, assets::TerrainLayer> layerByName;
    {
      const auto layers = preparer.terrainLayers(field, t);
      const auto &names = field.materials.empty() ? t.materials : field.materials;
      for (size_t i = 0; i < layers.size() && i < names.size(); ++i)
        layerByName.emplace(names[i], layers[i]);
    }
    for (auto &chunk : chunks) {
      const std::string name = t.file + "#chunk" + std::to_string(chunkIndex++);
      // A surface per layer, its coordinates in its layer's repeats
      // (assets::Preparer::terrainLayers); the sheets after the opaque ones.
      for (const bool overlay : {false, true}) {
        auto &surfaces = overlay ? chunk.overlays : chunk.surfaces;
        if (surfaces.empty())
          continue;
        MeshItem item;
        item.hash = fnv(overlay ? name + "#layers" : name);
        item.terrainOverlay = overlay;
        for (auto &surface : surfaces) {
          const auto found = layerByName.find(surface.material);
          const assets::TerrainLayer layer = found != layerByName.end() ? found->second : assets::TerrainLayer{};
          if (overlay && !layer.overlay)
            continue;
          for (auto &v : surface.vertices) {
            v.uv[0] /= layer.metresPerUv;
            v.uv[1] /= layer.metresPerUv;
          }
          item.materialHashes.push_back(overlay ? layer.overlay : layer.material);
          item.surfaces.push_back(std::move(surface));
        }
        if (item.surfaces.empty())
          continue;
        item.instances.push_back(scene::Transform{});
        push(*shared, std::move(item));
      }
    }
  }
  // Ground planes: a large quad at the plane's height.
  for (const auto &g : level.groundPlanes) {
    MeshItem item;
    item.hash = fnv("groundplane#" + g.material + std::to_string(g.z));
    mesh::Surface s;
    s.material = g.material;
    const float extent = 20000, repeat = std::max(0.01f, g.squareSize / std::max(0.01f, g.scaleU));
    for (int i = 0; i < 4; ++i) {
      mesh::Vertex v{};
      v.position[0] = (i & 1) ? extent : -extent;
      v.position[1] = (i & 2) ? extent : -extent;
      v.position[2] = g.z;
      v.normal[2] = 1;
      v.uv[0] = v.position[0] / repeat;
      v.uv[1] = -v.position[1] / repeat;
      s.vertices.push_back(v);
    }
    s.indices = {0, 1, 3, 0, 3, 2};
    item.materialHashes.push_back(material(g.material, false));
    item.surfaces.push_back(std::move(s));
    item.instances.push_back(scene::Transform{});
    push(*shared, std::move(item));
  }
  // Static shapes: one mesh per unique shape, an instance per TSStatic.
  std::unordered_map<std::string, std::vector<scene::Transform>> byShape;
  std::vector<std::string> order;
  for (const auto &s : level.statics) {
    auto &list = byShape[s.shape];
    if (list.empty())
      order.push_back(s.shape);
    list.push_back(s.transform);
  }
  size_t loaded = 0, failed = 0;
  uint64_t triangles = 0;
  // Small shapes (BEAMPT_BAKE_TRIANGLES or fewer triangles; 0: none) are
  // baked into one mesh per 128 m cell, a surface per material: gridmap_v2
  // places thousands of 4 m cubes, each instance of which would be a
  // G-buffer draw per material. Larger shapes stay instanced and share their
  // geometry.
  static const uint32_t bakeLimit = [] {
    char v[16];
    return GetEnvironmentVariableA("BEAMPT_BAKE_TRIANGLES", v, sizeof(v)) ? uint32_t(std::atoi(v)) : 1000u;
  }();
  constexpr float bakeCell = 128;
  struct Cell {
    std::vector<uint64_t> materials; // in first-use order
    std::unordered_map<uint64_t, mesh::Surface> surfaces;
  };
  std::map<std::pair<int32_t, int32_t>, Cell> cells;
  size_t bakedInstances = 0;
  auto bake = [&](const shape::Shape &shape, const std::vector<uint64_t> &hashes,
                  const std::vector<scene::Transform> &instances) {
    for (const auto &t : instances) {
      const auto key = std::make_pair(int32_t(std::floor(t.m[0][3] / bakeCell)), int32_t(std::floor(t.m[1][3] / bakeCell)));
      Cell &cell = cells[key];
      // Normals by the inverse transpose of the linear part; a mirroring
      // transform reverses the winding, which is restored.
      const float(*m)[4] = t.m;
      float cof[3][3];
      for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {
          const int r1 = (r + 1) % 3, r2 = (r + 2) % 3, c1 = (c + 1) % 3, c2 = (c + 2) % 3;
          cof[r][c] = m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1];
        }
      const float det = m[0][0] * cof[0][0] + m[0][1] * cof[0][1] + m[0][2] * cof[0][2];
      ++bakedInstances;
      for (size_t i = 0; i < shape.surfaces.size(); ++i) {
        const auto &src = shape.surfaces[i];
        auto [found, added] = cell.surfaces.try_emplace(hashes[i]);
        if (added)
          cell.materials.push_back(hashes[i]);
        mesh::Surface &dst = found->second;
        if (added)
          dst.material = src.material;
        const uint32_t base = uint32_t(dst.vertices.size());
        for (const auto &v : src.vertices) {
          mesh::Vertex w = v;
          t.apply(v.position, w.position);
          // cof is the inverse transpose times det: its sign keeps normals outward.
          float n[3];
          for (int r = 0; r < 3; ++r)
            n[r] = (cof[r][0] * v.normal[0] + cof[r][1] * v.normal[1] + cof[r][2] * v.normal[2]) * (det < 0 ? -1.f : 1.f);
          const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
          for (int r = 0; r < 3; ++r)
            w.normal[r] = len > 0 ? n[r] / len : v.normal[r];
          dst.vertices.push_back(w);
        }
        for (size_t k = 0; k + 2 < src.indices.size(); k += 3) {
          const uint32_t a = base + src.indices[k], b = base + src.indices[k + 1], c = base + src.indices[k + 2];
          if (det < 0)
            dst.indices.insert(dst.indices.end(), {a, c, b});
          else
            dst.indices.insert(dst.indices.end(), {a, b, c});
        }
      }
    }
  };
  for (const auto &path : order) {
    if (cancelled(generation))
      return;
    shape::Shape shape;
    if (!shape::load(fs, path, shape, &error)) {
      if (++failed <= 20)
        log("world: shape %s: %s", path.c_str(), error.c_str());
      continue;
    }
    if (shape.surfaces.empty())
      continue;
    MeshItem item;
    item.hash = fnv(path);
    for (auto &surf : shape.surfaces)
      item.materialHashes.push_back(material(surf.material, false));
    triangles += uint64_t(shape.triangles) * byShape[path].size();
    if (shape.triangles <= bakeLimit) {
      bake(shape, item.materialHashes, byShape[path]);
    } else {
      item.surfaces = std::move(shape.surfaces);
      item.instances = std::move(byShape[path]);
      push(*shared, std::move(item));
    }
    if (++loaded % 100 == 0)
      setStatus(*shared, "level " + level.name + ": " + std::to_string(loaded) + "/" + std::to_string(order.size()) +
                             " shapes read");
  }
  size_t bakedSurfaces = 0;
  for (auto &[key, cell] : cells) {
    if (cancelled(generation))
      return;
    MeshItem item;
    item.hash = fnv(levelDir + "#cell" + std::to_string(key.first) + "," + std::to_string(key.second));
    for (uint64_t hash : cell.materials) {
      item.materialHashes.push_back(hash);
      item.surfaces.push_back(std::move(cell.surfaces[hash]));
    }
    bakedSurfaces += item.surfaces.size();
    item.instances.push_back(scene::Transform{});
    push(*shared, std::move(item));
  }
  if (bakedInstances)
    log("world: %zu instances of shapes up to %u triangles baked into %zu cells of %.0f m (%zu surfaces)",
        bakedInstances, bakeLimit, cells.size(), bakeCell, bakedSurfaces);
  char line[256];
  std::snprintf(line, sizeof(line),
                "level %s read in %.1f s: %zu shapes (%zu failed), %zu statics, %llu instanced triangles, "
                "%zu textures, %zu materials",
                level.name.c_str(), seconds(), loaded, failed, level.statics.size(),
                static_cast<unsigned long long>(triangles), preparer.textureCount(), preparer.materialCount());
  setStatus(*shared, line);
  std::lock_guard<std::mutex> guard(shared->lock);
  shared->done = true;
}

void createMesh(remixapi_Interface &api, MeshItem &m) {
  if (!g_live.fallback)
    g_live.fallback = g_live.cache.createMaterial(api, 0xBEA3F00Dull, nullptr);
  std::vector<std::vector<remixapi_HardcodedVertex>> vertices(m.surfaces.size());
  std::vector<remixapi_MeshInfoSurfaceTriangles> surfaces;
  for (size_t i = 0; i < m.surfaces.size(); ++i) {
    const auto &s = m.surfaces[i];
    auto &out = vertices[i];
    out.resize(s.vertices.size());
    for (size_t v = 0; v < s.vertices.size(); ++v) {
      remixapi_HardcodedVertex hv = {};
      std::memcpy(hv.position, s.vertices[v].position, sizeof(hv.position));
      std::memcpy(hv.normal, s.vertices[v].normal, sizeof(hv.normal));
      std::memcpy(hv.texcoord, s.vertices[v].uv, sizeof(hv.texcoord));
      hv.color = 0xFFFFFFFF;
      out[v] = hv;
    }
    remixapi_MeshInfoSurfaceTriangles tri = {};
    tri.vertices_values = out.data();
    tri.vertices_count = out.size();
    tri.indices_values = s.indices.data();
    tri.indices_count = s.indices.size();
    const remixapi_MaterialHandle found = m.materialHashes[i] ? g_live.cache.material(m.materialHashes[i]) : nullptr;
    tri.material = found ? found : g_live.fallback;
    surfaces.push_back(tri);
    g_live.triangles += s.indices.size() / 3 * m.instances.size();
  }
  remixapi_MeshInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  info.hash = m.hash;
  info.surfaces_values = surfaces.data();
  info.surfaces_count = uint32_t(surfaces.size());
  remixapi_MeshHandle mesh = nullptr;
  if (api.CreateMesh(&info, &mesh) != REMIXAPI_ERROR_CODE_SUCCESS) {
    log("world: CreateMesh failed (%zu surfaces)", surfaces.size());
    return;
  }
  g_live.meshes.push_back(mesh);
  static const auto add = sceneFunction<PFN_remixapi_AddSceneInstancesEXT>("remixapi_AddSceneInstancesEXT");
  if (!add) {
    log("world: remix.dll has no remixapi_AddSceneInstancesEXT");
    return;
  }
  remixapi_InstanceInfoBlendEXT overlayBlend = {};
  overlayBlend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
  overlayBlend.alphaTestCompareOp = 7;
  overlayBlend.alphaBlendEnabled = 1;
  overlayBlend.srcColorBlendFactor = overlayBlend.srcAlphaBlendFactor = 6; // SRC_ALPHA
  overlayBlend.dstColorBlendFactor = overlayBlend.dstAlphaBlendFactor = 7; // ONE_MINUS_SRC_ALPHA
  overlayBlend.writeMask = 15;
  overlayBlend.textureAlphaOperation = 1; // select argument 1: constant 1 (no texture, no vertex alpha)
  overlayBlend.textureAlphaArg1Source = 0;
  std::vector<remixapi_InstanceInfo> infos(m.instances.size());
  for (size_t i = 0; i < m.instances.size(); ++i) {
    remixapi_InstanceInfo &inst = infos[i];
    inst = {};
    inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst.mesh = mesh;
    std::memcpy(inst.transform.matrix, m.instances[i].m, sizeof(inst.transform.matrix));
    inst.doubleSided = m.doubleSided;
    if (m.terrainOverlay) {
      // Coverage: the material's alone (its modulation's alpha shaped by its
      // blend mask), blended over what is below.
      inst.pNext = &overlayBlend;
      inst.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC | REMIXAPI_INSTANCE_CATEGORY_BIT_TERRAIN;
    }
  }
  std::vector<uint64_t> handles(infos.size());
  if (add(infos.data(), uint32_t(infos.size()), handles.data()) == REMIXAPI_ERROR_CODE_SUCCESS)
    g_live.instances.insert(g_live.instances.end(), handles.begin(), handles.end());
  else
    log("world: AddSceneInstancesEXT refused %zu instances", infos.size());
}

void createSun(remixapi_Interface &api, const SunItem &s) {
  if (g_live.sunLight) {
    api.DestroyLight(g_live.sunLight);
    g_live.sunLight = nullptr;
  }
  remixapi_LightInfoDistantEXT distant = {};
  distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
  distant.direction = {s.direction[0], s.direction[1], s.direction[2]};
  distant.angularDiameterDegrees = 0.53f;
  distant.volumetricRadianceScale = 1;
  remixapi_LightInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  info.pNext = &distant;
  info.hash = 0x53554E;
  info.radiance = {s.radiance[0], s.radiance[1], s.radiance[2]};
  if (api.CreateLight(&info, &g_live.sunLight) != REMIXAPI_ERROR_CODE_SUCCESS) {
    g_live.sunLight = nullptr;
    log("world: CreateLight (sun) failed");
  }
  // The NUMOS sky (when the runtime has it) puts its sun where the level's is.
  using SetSkyLights = remixapi_ErrorCode(REMIXAPI_CALL *)(const remixapi_SkyLightsEXT *);
  if (const auto setSkyLights = sceneFunction<SetSkyLights>("remixapi_SetSkyLightsEXT")) {
    remixapi_SkyLightsEXT sky = {};
    sky.structSize = sizeof(sky);
    sky.version = 1;
    sky.flags = REMIXAPI_SKY_LIGHTS_SUN_EXT;
    for (int i = 0; i < 3; ++i)
      sky.sunDirection[i] = -s.direction[i];
    setSkyLights(&sky);
  }
  log("world: sun direction (%.2f %.2f %.2f) radiance %.2f", s.direction[0], s.direction[1], s.direction[2],
      s.radiance[0]);
}

void destroyLive(remixapi_Interface &api) {
  static const auto remove = sceneFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  if (remove && !g_live.instances.empty())
    remove(g_live.instances.data(), uint32_t(g_live.instances.size()));
  for (auto h : g_live.meshes)
    api.DestroyMesh(h);
  g_live.cache.destroyAll(api); // the fallback is among its materials
  if (g_live.sunLight)
    api.DestroyLight(g_live.sunLight);
  g_live = Live{};
}

} // namespace

void setInstallDir(const std::string &dir) { g_installDir = dir; }

void requestLoad(const std::string &levelDir) {
  std::lock_guard<std::mutex> guard(g_requestLock);
  const uint64_t generation = ++g_generation;
  // A previous worker stops at its next cancellation check; it owns its
  // Shared, so it is not waited for (this runs on the game's Lua thread).
  g_currentDir = levelDir;
  if (levelDir.empty()) {
    g_current = nullptr;
    log("world: unload requested");
    return;
  }
  auto shared = std::make_shared<Shared>();
  g_current = shared;
  log("world: load requested: %s", levelDir.c_str());
  std::thread(loadWorker, shared, levelDir, generation).detach();
}

void update(remixapi_Interface &api, double budgetMs) {
  std::shared_ptr<Shared> current;
  {
    std::lock_guard<std::mutex> guard(g_requestLock);
    current = g_current;
  }
  if (g_rebuild) {
    g_rebuild = false;
    std::string dir;
    {
      std::lock_guard<std::mutex> guard(g_requestLock);
      dir = g_currentDir;
    }
    if (!dir.empty()) {
      requestLoad(dir);
      std::lock_guard<std::mutex> guard(g_requestLock);
      current = g_current;
    }
  }
  if (current != g_live.shared) {
    destroyLive(api);
    g_live.shared = current;
  }
  if (!current) {
    g_liveTextures = g_liveMaterials = g_liveMeshes = g_liveInstances = 0;
    g_liveTriangles = 0;
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  for (;;) {
    Item item;
    {
      std::lock_guard<std::mutex> guard(current->lock);
      if (current->queue.empty())
        break;
      item = std::move(current->queue.front());
      current->queue.pop_front();
    }
    if (auto *t = std::get_if<TextureItem>(&item))
      g_live.cache.createTexture(api, *t);
    else if (auto *m = std::get_if<MaterialItem>(&item))
      g_live.cache.createMaterial(api, m->hash, m);
    else if (auto *mesh = std::get_if<MeshItem>(&item))
      createMesh(api, *mesh);
    else if (auto *sun = std::get_if<SunItem>(&item))
      createSun(api, *sun);
    if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budgetMs)
      break;
  }
  // Lights are drawn every frame; the NUMOS sky, while it renders, lights the
  // scene with its own sun or moon.
  if (g_live.sunLight && !sky::rendering())
    api.DrawLightInstance(g_live.sunLight);
  g_liveTextures = g_live.cache.textureCount();
  g_liveMaterials = g_live.cache.materialCount();
  g_liveMeshes = g_live.meshes.size();
  g_liveInstances = g_live.instances.size();
  g_liveTriangles = g_live.triangles;
}

void releaseAll(remixapi_Interface &api) {
  // The handles die with the runtime; the next update() after a restart sees
  // a level it has not built and rebuilds it from the queue's source.
  destroyLive(api);
  g_rebuild = true;
}

bool sun(float direction[3], float radiance[3]) {
  std::shared_ptr<Shared> current;
  {
    std::lock_guard<std::mutex> guard(g_requestLock);
    current = g_current;
  }
  if (!current)
    return false;
  std::lock_guard<std::mutex> guard(current->lock);
  if (!current->sunValid)
    return false;
  std::memcpy(direction, current->sunDirection, 3 * sizeof(float));
  std::memcpy(radiance, current->sunRadiance, 3 * sizeof(float));
  return true;
}

bool spawnPoint(float position[3]) {
  std::shared_ptr<Shared> current;
  {
    std::lock_guard<std::mutex> guard(g_requestLock);
    current = g_current;
  }
  if (!current)
    return false;
  std::lock_guard<std::mutex> guard(current->lock);
  if (!current->spawnValid)
    return false;
  std::memcpy(position, current->spawn, 3 * sizeof(float));
  return true;
}

std::string status() {
  std::shared_ptr<Shared> current;
  {
    std::lock_guard<std::mutex> guard(g_requestLock);
    current = g_current;
  }
  if (!current)
    return "no level";
  std::string s;
  size_t queued;
  {
    std::lock_guard<std::mutex> guard(current->lock);
    s = current->status;
    queued = current->queue.size();
  }
  char tail[160];
  std::snprintf(tail, sizeof(tail), " | live: %zu textures, %zu materials, %zu meshes, %zu instances, %llu tris; %zu queued",
                g_liveTextures.load(), g_liveMaterials.load(), g_liveMeshes.load(), g_liveInstances.load(),
                static_cast<unsigned long long>(g_liveTriangles.load()), queued);
  return s + tail;
}

} // namespace beampt::world
