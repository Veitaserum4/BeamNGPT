#include "host/level_world.h"
#include "host/log.h"
#include "host/remix_assets.h"
#include "host/sky.h"

#include <windows.h>

#include <remix/remix_native_ext.h>
#include <remix/remix_sky_ext.h>

#include <algorithm>
#include <array>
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
#include "level/shore.h"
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
  // Sheets blended by their coverage over what is below:
  //   TerrainLayer: a terrain layer's over the layers below
  //     (terrain::Chunk::overlays), as SourcePT draws a displacement's second
  //     layer; the coverage its material's.
  //   Wet: wet ground over the terrain; the coverage the vertices' alpha.
  //   Foam: shore foam over the water; the texture's alpha times 4 x the
  //     vertices' (BeamNG's opacities reach past 1).
  enum class Sheet { None, TerrainLayer, Wet, Foam } sheet = Sheet::None;
  // A detail level of a LOD group (LodGroupItem; 0: none): instance i is
  // placement i's mesh at level lodLevel.
  uint32_t lodGroup = 0, lodLevel = 0;
};
// Placements that draw one of several detail levels (BeamNG's LODs): level k
// beyond thresholds[k - 1] metres (thresholds rising; less `slack`, the
// distance from the centre to the placement's near side).
struct LodPlacement {
  float centre[3] = {};
  float slack = 0;
  std::vector<float> thresholds;
};
struct LodGroupItem {
  uint32_t id = 0, levels = 1;
  std::vector<bool> empty; // per level: nothing drawn there
  std::vector<LodPlacement> placements;
};
struct SunItem {
  float direction[3], radiance[3];
};
// An ocean (WaterPlane) whose waves move: drawn on the render thread round
// the camera every frame (see updateOcean).
struct OceanItem {
  uint64_t material = 0;
  float z = 0, centre[2] = {}, metresPerUv = 1;
  scene::Water::Wave waves[3];
  float waveMagnitude = 1, undulateMaxDist = 50;
};
using Item = std::variant<TextureItem, MaterialItem, MeshItem, SunItem, OceanItem, LodGroupItem>;

// Where a body of water is, for the camera inside it.
struct WaterVolume {
  scene::Water::Kind kind = scene::Water::Kind::Plane;
  float z = 0;                  // Plane: the surface
  scene::Transform toLocal;     // Block: world to the unit box (x, y in -0.5..0.5, z in -1..0)
  std::vector<std::array<float, 5>> river; // River samples: x y z, half width, depth
  assets::WaterMedium medium;
};

struct Shared {
  std::mutex lock;
  std::deque<Item> queue;
  std::string status = "no level";
  bool done = false;
  bool sunValid = false;
  float sunDirection[3] = {0, 0, -1}, sunRadiance[3] = {0, 0, 0};
  bool spawnValid = false;
  float spawn[3] = {};
  std::vector<WaterVolume> waters;
};

// The inverse of an affine transform (identity when singular).
scene::Transform inverse(const scene::Transform &t) {
  const float(*m)[4] = t.m;
  const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  scene::Transform r;
  if (std::fabs(det) < 1e-12f)
    return r;
  const float inv = 1 / det;
  r.m[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * inv;
  r.m[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * inv;
  r.m[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * inv;
  r.m[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * inv;
  r.m[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * inv;
  r.m[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * inv;
  r.m[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * inv;
  r.m[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * inv;
  r.m[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * inv;
  for (int i = 0; i < 3; ++i)
    r.m[i][3] = -(r.m[i][0] * m[0][3] + r.m[i][1] * m[1][3] + r.m[i][2] * m[2][3]);
  return r;
}

// A Catmull-Rom point (and width, depth, normal: the node's fields 3..7)
// between nodes b and c of a, b, c, d.
std::array<float, 8> catmullRom(const std::array<float, 8> &a, const std::array<float, 8> &b,
                                const std::array<float, 8> &c, const std::array<float, 8> &d, float t) {
  std::array<float, 8> out;
  const float t2 = t * t, t3 = t2 * t;
  for (int i = 0; i < 3; ++i)
    out[i] = 0.5f * (2 * b[i] + (c[i] - a[i]) * t + (2 * a[i] - 5 * b[i] + 4 * c[i] - d[i]) * t2 +
                     (3 * b[i] - a[i] - 3 * c[i] + d[i]) * t3);
  for (int i = 3; i < 8; ++i)
    out[i] = b[i] + (c[i] - b[i]) * t;
  return out;
}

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
  // The ocean: a wave grid round the camera and the still water round it
  // (a square ring of 8 quads whose hole is the grid).
  struct Ocean {
    OceanItem item;
    remixapi_MeshHandle waves = nullptr, ring = nullptr;
    uint32_t n = 0;          // grid quads a side
    float spacing = 1;       // metres between grid vertices
    std::vector<float> positions, normals, texcoords, ringPositions, ringTexcoords;
    float lastCentre[2] = {1e30f, 1e30f};
    bool lastFlat = false;
    std::chrono::steady_clock::time_point start;
  };
  std::unique_ptr<Ocean> ocean;
  // LOD groups (LodGroupItem): each placement's instance per level, and the
  // level shown.
  struct LodLive {
    LodPlacement placement;
    uint32_t current = 0;
    std::vector<uint64_t> handles; // per level (0: not created)
  };
  struct LodGroupLive {
    uint32_t levels = 1;
    std::vector<bool> empty;
    std::vector<LodLive> placements;
  };
  std::unordered_map<uint32_t, LodGroupLive> lodGroups;
  uint32_t lodFrame = 0;
  uint64_t lodSwitches = 0;
};
Live g_live;
// Counts for status(), which runs on other threads.
std::atomic<size_t> g_liveTextures{0}, g_liveMaterials{0}, g_liveMeshes{0}, g_liveInstances{0};
std::atomic<uint64_t> g_liveTriangles{0}, g_liveLodSwitches{0};

// The camera's position (setViewer), for the ocean's waves.
std::mutex g_viewerLock;
float g_viewer[3] = {0, 0, 1e6f};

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

// A body of water, for the sheets at its shore.
struct ShoreWater {
  const scene::Water *water;
  WaterVolume volume;
};
// A terrain triangle near water.
struct ShoreTriangle {
  float position[3][3], normal[3][3];
};

// A body of water's surface height over (x, y), and its extent ({x0, y0,
// x1, y1}; planes everywhere).
shore::Surface surfaceOf(const ShoreWater &sw, float bounds[4]) {
  const WaterVolume &v = sw.volume;
  bounds[0] = bounds[1] = -1e30f;
  bounds[2] = bounds[3] = 1e30f;
  if (v.kind == scene::Water::Kind::Plane) {
    const float z = v.z;
    return [z](float, float, float &out) {
      out = z;
      return true;
    };
  }
  if (v.kind == scene::Water::Kind::Block) {
    // Its top: the plane through its position along its local up.
    const scene::Transform &t = sw.water->transform;
    static const float up[3] = {0, 0, 1}, origin[3] = {0, 0, 0};
    float p0[3], n[3];
    t.apply(origin, p0);
    t.applyDir(up, n);
    if (std::fabs(n[2]) < 1e-6f)
      return [](float, float, float &) { return false; };
    bounds[0] = bounds[1] = 1e30f;
    bounds[2] = bounds[3] = -1e30f;
    for (const float cx : {-0.5f, 0.5f})
      for (const float cy : {-0.5f, 0.5f}) {
        const float local[3] = {cx, cy, 0};
        float p[3];
        t.apply(local, p);
        bounds[0] = std::min(bounds[0], p[0]), bounds[1] = std::min(bounds[1], p[1]);
        bounds[2] = std::max(bounds[2], p[0]), bounds[3] = std::max(bounds[3], p[1]);
      }
    const scene::Transform toLocal = v.toLocal;
    return [=](float x, float y, float &out) {
      out = p0[2] - (n[0] * (x - p0[0]) + n[1] * (y - p0[1])) / n[2];
      const float world[3] = {x, y, out};
      float l[3];
      toLocal.apply(world, l);
      return std::fabs(l[0]) <= 0.5f && std::fabs(l[1]) <= 0.5f;
    };
  }
  // A river: its nearest segment's height, within its width.
  bounds[0] = bounds[1] = 1e30f;
  bounds[2] = bounds[3] = -1e30f;
  for (const auto &r : v.river) {
    bounds[0] = std::min(bounds[0], r[0] - r[3]), bounds[1] = std::min(bounds[1], r[1] - r[3]);
    bounds[2] = std::max(bounds[2], r[0] + r[3]), bounds[3] = std::max(bounds[3], r[1] + r[3]);
  }
  const auto *river = &v.river;
  return [river](float x, float y, float &out) {
    float best = 1e30f;
    bool found = false;
    for (size_t i = 0; i + 1 < river->size(); ++i) {
      const auto &a = (*river)[i], &b = (*river)[i + 1];
      const float dx = b[0] - a[0], dy = b[1] - a[1], length2 = dx * dx + dy * dy;
      const float t = length2 > 0 ? std::clamp(((x - a[0]) * dx + (y - a[1]) * dy) / length2, 0.0f, 1.0f) : 0;
      const float ex = a[0] + dx * t - x, ey = a[1] + dy * t - y, d2 = ex * ex + ey * ey;
      const float half = a[3] + (b[3] - a[3]) * t;
      if (d2 <= half * half && d2 < best) {
        best = d2;
        out = a[2] + (b[2] - a[2]) * t;
        found = true;
      }
    }
    return found;
  };
}

// The sheets at the shores: wet ground over the terrain the water covers (and
// a band up the shore the waves wet), foam over the water where it is
// shallow. Cut by depth (shore::slice) so BeamNG's curves hold across large
// flat triangles; meshes by 256 m cells.
void buildShore(Shared &shared, assets::Preparer &preparer, const std::vector<ShoreWater> &waters,
                const std::vector<ShoreTriangle> &triangles, float wetMaxDepth) {
  if (waters.empty() || triangles.empty())
    return;
  auto envFloat = [](const char *name, float fallback) {
    char v[32];
    return GetEnvironmentVariableA(name, v, sizeof(v)) ? float(std::atof(v)) : fallback;
  };
  static const float foamLift = envFloat("BEAMPT_FOAM_LIFT", 0.02f);
  static const float foamScale = std::max(0.0f, envFloat("BEAMPT_FOAM_SCALE", 1.0f));
  static const float wetBandOverride = envFloat("BEAMPT_WET_BAND", -1.0f);
  static const float wetScale = std::max(0.0f, envFloat("BEAMPT_WET_SCALE", 1.0f));
  constexpr float cell = 256;
  const auto started = std::chrono::steady_clock::now();
  uint32_t index = 0;
  for (const auto &sw : waters) {
    const scene::Water &w = *sw.water;
    const uint32_t waterIndex = index++;
    float bounds[4];
    const shore::Surface surface = surfaceOf(sw, bounds);
    // The waves' reach up the shore (their summed height) and a little more.
    float waves = 0;
    if (w.kind == scene::Water::Kind::Plane)
      for (const auto &wave : w.waves)
        waves += std::fabs(wave.magnitude * w.waveMagnitude);
    const float band = wetBandOverride >= 0 ? wetBandOverride : 0.15f + std::min(waves, 1.0f);
    const float darkening = std::clamp(w.wetDarkening * wetScale, 0.0f, 1.0f);
    // Wet ground to where the water hides it (its fog), at most wetMaxDepth.
    const float deep = std::max(std::min(wetMaxDepth, sw.volume.medium.fogEnd), w.wetDepth + 0.5f);
    std::vector<float> wetLevels = {-band, 0, std::max(w.wetDepth, 0.01f), deep * 0.75f, deep};
    std::sort(wetLevels.begin(), wetLevels.end());
    wetLevels.erase(std::unique(wetLevels.begin(), wetLevels.end(),
                                [](float a, float b) { return std::fabs(a - b) < 1e-3f; }),
                    wetLevels.end());
    const float foamDepth = w.foamMaxDepth;
    std::vector<float> foamLevels;
    for (int k = 0; k <= 8; ++k)
      foamLevels.push_back(foamDepth * k / 8);
    foamLevels.push_back(foamDepth * std::sqrt(0.2f)); // the peak (foamAmount 0.8)
    std::sort(foamLevels.begin(), foamLevels.end());
    const float foamOpacity = w.foamOpacity * foamScale;
    const uint64_t wetMaterial = darkening > 0.001f ? preparer.wetGround() : 0;
    const uint64_t foamMaterial = foamOpacity > 0.001f && foamDepth > 0.01f ? preparer.foam(w) : 0;
    std::map<std::pair<int, int>, mesh::Surface> wet, foam;
    std::vector<shore::Vertex> pieces;
    size_t wetTriangles = 0, foamTriangles = 0;
    auto emit = [&](std::map<std::pair<int, int>, mesh::Surface> &cells, const shore::Vertex *v, const float alpha[3],
                    bool flat) {
      const float cx = (v[0].position[0] + v[1].position[0] + v[2].position[0]) / 3,
                  cy = (v[0].position[1] + v[1].position[1] + v[2].position[1]) / 3;
      mesh::Surface &s = cells[{int(std::floor(cx / cell)), int(std::floor(cy / cell))}];
      const uint32_t base = uint32_t(s.vertices.size());
      for (int k = 0; k < 3; ++k) {
        mesh::Vertex out{};
        std::memcpy(out.position, v[k].position, sizeof(out.position));
        if (flat) {
          // On the water: its surface over this point, lifted.
          out.position[2] = v[k].position[2] + v[k].depth + foamLift;
          out.normal[2] = 1;
          out.uv[0] = out.position[0] / std::max(w.foamScale, 0.05f);
          out.uv[1] = out.position[1] / std::max(w.foamScale, 0.05f);
        } else {
          const float *n = v[k].normal;
          const float length = std::max(std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]), 1e-6f);
          for (int c = 0; c < 3; ++c)
            out.normal[c] = n[c] / length;
          out.uv[0] = out.position[0];
          out.uv[1] = out.position[1];
        }
        out.color = (uint32_t(std::lround(std::clamp(alpha[k], 0.0f, 1.0f) * 255)) << 24) | 0x00FFFFFFu;
        s.vertices.push_back(out);
      }
      s.indices.insert(s.indices.end(), {base, base + 1, base + 2});
    };
    for (const auto &t : triangles) {
      const float x0 = std::min({t.position[0][0], t.position[1][0], t.position[2][0]}),
                  x1 = std::max({t.position[0][0], t.position[1][0], t.position[2][0]}),
                  y0 = std::min({t.position[0][1], t.position[1][1], t.position[2][1]}),
                  y1 = std::max({t.position[0][1], t.position[1][1], t.position[2][1]});
      if (x1 < bounds[0] || y1 < bounds[1] || x0 > bounds[2] || y0 > bounds[3])
        continue;
      if (wetMaterial) {
        pieces.clear();
        shore::slice(t.position, t.normal, surface, wetLevels, pieces);
        for (size_t i = 0; i + 2 < pieces.size(); i += 3) {
          float alpha[3];
          for (int k = 0; k < 3; ++k)
            alpha[k] = shore::wetAmount(pieces[i + k].depth, w.wetDepth, darkening, band, deep);
          if (alpha[0] < 0.002f && alpha[1] < 0.002f && alpha[2] < 0.002f)
            continue;
          emit(wet, &pieces[i], alpha, false);
          ++wetTriangles;
        }
      }
      if (foamMaterial) {
        pieces.clear();
        shore::slice(t.position, nullptr, surface, foamLevels, pieces);
        for (size_t i = 0; i + 2 < pieces.size(); i += 3) {
          float alpha[3];
          // Times the texture's alpha x 4 (InstanceInfoBlendEXT modulate4x):
          // BeamNG's saturate(amount x opacity x alpha) for opacities to 4.
          for (int k = 0; k < 3; ++k)
            alpha[k] = shore::foamAmount(pieces[i + k].depth, foamDepth) * foamOpacity / 4;
          if (alpha[0] < 0.002f && alpha[1] < 0.002f && alpha[2] < 0.002f)
            continue;
          emit(foam, &pieces[i], alpha, true);
          ++foamTriangles;
        }
      }
    }
    for (auto *cells : {&wet, &foam}) {
      const bool isFoam = cells == &foam;
      for (auto &[key, s] : *cells) {
        MeshItem item;
        item.hash = fnv("shore#" + std::string(isFoam ? "foam#" : "wet#") + std::to_string(waterIndex) + "#" +
                        std::to_string(key.first) + "," + std::to_string(key.second));
        item.sheet = isFoam ? MeshItem::Sheet::Foam : MeshItem::Sheet::Wet;
        s.material = isFoam ? "foam" : "wet ground";
        item.materialHashes.push_back(isFoam ? foamMaterial : wetMaterial);
        item.surfaces.push_back(std::move(s));
        item.instances.push_back(scene::Transform{});
        push(shared, std::move(item));
      }
    }
    log("world: shore of %s: wet ground %zu triangles (darkening %.2f at %.2f m, from %.2f m up the shore to %.1f m "
        "down), foam %zu triangles (to %.2f m deep, opacity %.2f, every %.1f m)",
        w.name.empty() ? "water" : w.name.c_str(), wetTriangles, darkening, w.wetDepth, band, deep, foamTriangles,
        foamDepth, foamOpacity, w.foamScale);
  }
  log("world: shore sheets from %zu terrain triangles in %.0f ms", triangles.size(),
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
}


// BeamNG's detail selection (Torque's): a shape draws the first of its
// levels whose size is at most its size on screen, in pixels: here its
// bounding diameter on a 1080-line screen at a 65 degree field of view, times
// BEAMPT_LOD_SCALE (BEAMPT_LOD=0: always the highest detail).
float lodPixelsPerMetre() {
  static const float k = [] {
    char v[16];
    const float scale = GetEnvironmentVariableA("BEAMPT_LOD_SCALE", v, sizeof(v)) ? float(std::atof(v)) : 1.0f;
    return 1080.0f / (2 * std::tan(32.5f * 3.14159265f / 180)) * std::max(scale, 0.01f);
  }();
  return k;
}
bool lodEnabled() {
  static const bool on = [] {
    char v[8];
    return !(GetEnvironmentVariableA("BEAMPT_LOD", v, sizeof(v)) && v[0] == '0');
  }();
  return on;
}
// A shape's level boundaries for a placement of this diameter (metres):
// beyond thresholds[k - 1] it is smaller on screen than level k - 1's size.
std::vector<float> shapeThresholds(const shape::Shape &shape, float diameter) {
  std::vector<float> out;
  int size = shape.detailSize;
  for (const auto &level : shape.lower) {
    out.push_back(diameter * lodPixelsPerMetre() / float(std::max(size, 1)));
    size = level.size;
  }
  return out;
}
uint32_t levelAt(const std::vector<float> &thresholds, float distance) {
  uint32_t level = 0;
  while (level < thresholds.size() && distance > thresholds[level])
    ++level;
  return level;
}
// A placement's centre and bounding diameter (the shape's bounds through the
// instance's transform).
void placementOf(const shape::Shape &shape, const scene::Transform &t, float centre[3], float &diameter) {
  const auto &b = shape.bounds;
  float local[3], size2 = 0;
  for (int i = 0; i < 3; ++i) {
    local[i] = b.valid() ? (b.min[i] + b.max[i]) * 0.5f : 0;
    const float extent = b.valid() ? b.max[i] - b.min[i] : 0;
    size2 += extent * extent;
  }
  t.apply(local, centre);
  float scale = 0;
  for (int c = 0; c < 3; ++c)
    scale = std::max(scale, std::sqrt(t.m[0][c] * t.m[0][c] + t.m[1][c] * t.m[1][c] + t.m[2][c] * t.m[2][c]));
  diameter = std::sqrt(size2) * scale;
}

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

  // The terrain near water (its triangles, for the shore's sheets): from the
  // deepest the sheets reach below the lowest surface to the wet band above
  // the highest.
  static const bool shoreEnabled = [] {
    char v[8];
    return !(GetEnvironmentVariableA("BEAMPT_SHORE", v, sizeof(v)) && v[0] == '0');
  }();
  static const float wetMaxDepth = [] {
    char v[16];
    return GetEnvironmentVariableA("BEAMPT_WET_MAX_DEPTH", v, sizeof(v)) ? std::max(0.5f, float(std::atof(v))) : 8.0f;
  }();
  float shoreLow = 1e30f, shoreHigh = -1e30f;
  for (const auto &w : shoreEnabled ? level.waters : std::vector<scene::Water>{}) {
    float zs[2] = {w.transform.m[2][3], w.transform.m[2][3]};
    if (w.kind == scene::Water::Kind::Block) {
      // Its top's corners.
      zs[0] = 1e30f, zs[1] = -1e30f;
      for (const float cx : {-0.5f, 0.5f})
        for (const float cy : {-0.5f, 0.5f}) {
          const float local[3] = {cx, cy, 0};
          float p[3];
          w.transform.apply(local, p);
          zs[0] = std::min(zs[0], p[2]), zs[1] = std::max(zs[1], p[2]);
        }
    } else if (w.kind == scene::Water::Kind::River) {
      zs[0] = 1e30f, zs[1] = -1e30f;
      for (const auto &n : w.nodes)
        zs[0] = std::min(zs[0], n[2]), zs[1] = std::max(zs[1], n[2]);
    }
    shoreLow = std::min(shoreLow, zs[0] - std::max({wetMaxDepth, w.foamMaxDepth, w.wetDepth}) - 0.5f);
    shoreHigh = std::max(shoreHigh, zs[1] + 2.0f);
  }
  std::vector<ShoreTriangle> shoreTriangles;
  // Terrain: one mesh per chunk, UVs in the material's texture repeats.
  uint32_t chunkIndex = 0;
  bool haveCentre = false;
  float levelCentre[2] = {0, 0}; // the first terrain's middle (the ocean's)
  for (const auto &t : level.terrains) {
    if (cancelled(generation))
      return;
    std::vector<uint8_t> bytes;
    terrain::HeightField field;
    if (!fs.read(t.file, bytes) || !terrain::parse(bytes, field, &error)) {
      log("world: terrain %s: %s", t.file.c_str(), error.c_str());
      continue;
    }
    if (!haveCentre) {
      haveCentre = true;
      levelCentre[0] = t.position[0] + field.size * t.squareSize * 0.5f;
      levelCentre[1] = t.position[1] + field.size * t.squareSize * 0.5f;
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
      if (shoreLow < shoreHigh)
        for (const auto &surface : chunk.surfaces)
          for (size_t i = 0; i + 2 < surface.indices.size(); i += 3) {
            const mesh::Vertex *v[3] = {&surface.vertices[surface.indices[i]],
                                        &surface.vertices[surface.indices[i + 1]],
                                        &surface.vertices[surface.indices[i + 2]]};
            if (std::max({v[0]->position[2], v[1]->position[2], v[2]->position[2]}) < shoreLow ||
                std::min({v[0]->position[2], v[1]->position[2], v[2]->position[2]}) > shoreHigh)
              continue;
            ShoreTriangle t;
            for (int k = 0; k < 3; ++k) {
              std::memcpy(t.position[k], v[k]->position, sizeof(t.position[k]));
              std::memcpy(t.normal[k], v[k]->normal, sizeof(t.normal[k]));
            }
            shoreTriangles.push_back(t);
          }
      // A surface per layer, its coordinates in its layer's repeats
      // (assets::Preparer::terrainLayers); the sheets after the opaque ones.
      for (const bool overlay : {false, true}) {
        auto &surfaces = overlay ? chunk.overlays : chunk.surfaces;
        if (surfaces.empty())
          continue;
        MeshItem item;
        item.hash = fnv(overlay ? name + "#layers" : name);
        item.sheet = overlay ? MeshItem::Sheet::TerrainLayer : MeshItem::Sheet::None;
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
  // Water: its surface, both sides seen (the camera's medium from below).
  static const bool waterEnabled = [] {
    char v[8];
    return !(GetEnvironmentVariableA("BEAMPT_WATER", v, sizeof(v)) && v[0] == '0');
  }();
  uint32_t waterIndex = 0;
  std::vector<ShoreWater> shoreWaters; // for the shore's sheets
  static const std::vector<scene::Water> noWaters;
  // (By pointer: shoreWaters keeps pointers into the level's list.)
  for (const auto &w : *(waterEnabled ? &level.waters : &noWaters)) {
    float metresPerUv = 1;
    WaterVolume volume;
    volume.kind = w.kind;
    const uint64_t materialHash = preparer.water(w, metresPerUv, volume.medium);
    MeshItem item;
    item.hash = fnv("water#" + w.name + "#" + std::to_string(waterIndex++));
    mesh::Surface s;
    s.material = w.name;
    auto vertex = [&](float x, float y, float z, float u, float v, const float n[3]) {
      mesh::Vertex vert{};
      vert.position[0] = x;
      vert.position[1] = y;
      vert.position[2] = z;
      std::memcpy(vert.normal, n, sizeof(vert.normal));
      vert.uv[0] = u / metresPerUv;
      vert.uv[1] = v / metresPerUv;
      s.vertices.push_back(vert);
    };
    static const float up[3] = {0, 0, 1};
    static const bool waves = [] {
      char v[8];
      return !(GetEnvironmentVariableA("BEAMPT_WATER_WAVES", v, sizeof(v)) && v[0] == '0');
    }();
    if (w.kind == scene::Water::Kind::Plane && waves && materialHash) {
      // Moving waves: built round the camera on the render thread.
      OceanItem ocean;
      ocean.material = materialHash;
      ocean.z = w.transform.m[2][3];
      std::memcpy(ocean.centre, levelCentre, sizeof(ocean.centre));
      ocean.metresPerUv = metresPerUv;
      std::copy_n(w.waves, 3, ocean.waves);
      ocean.waveMagnitude = w.waveMagnitude;
      ocean.undulateMaxDist = std::max(w.undulateMaxDist, 1.0f);
      volume.z = ocean.z;
      shoreWaters.push_back({&w, volume});
      push(*shared, std::move(ocean));
      std::lock_guard<std::mutex> guard(shared->lock);
      shared->waters.push_back(std::move(volume));
      continue;
    }
    if (w.kind == scene::Water::Kind::Plane) {
      // To the horizon: 16 x 16 tiles of 2.5 km round the level.
      const float z = w.transform.m[2][3], tile = 2500;
      volume.z = z;
      constexpr int n = 16;
      for (int j = 0; j <= n; ++j)
        for (int i = 0; i <= n; ++i) {
          const float x = levelCentre[0] + (i - n / 2) * tile, y = levelCentre[1] + (j - n / 2) * tile;
          // Coordinates from the tile's corner keep their precision.
          vertex(x, y, z, x - levelCentre[0], y - levelCentre[1], up);
        }
      for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
          const uint32_t a = j * (n + 1) + i;
          s.indices.insert(s.indices.end(), {a, a + 1, a + n + 2, a, a + n + 2, a + n + 1});
        }
    } else if (w.kind == scene::Water::Kind::Block) {
      volume.toLocal = inverse(w.transform);
      static const float corners[4][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}, {0.5f, 0.5f}};
      float normal[3];
      w.transform.applyDir(up, normal);
      const float length = std::max(std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]), 1e-6f);
      for (float &c : normal)
        c /= length;
      for (const auto &c : corners) {
        const float local[3] = {c[0], c[1], 0};
        float p[3];
        w.transform.apply(local, p);
        // Texture in world metres, as BeamNG's water.
        vertex(p[0], p[1], p[2], p[0], p[1], normal);
      }
      s.indices = {0, 1, 3, 0, 3, 2};
    } else {
      // The river's spline, a cross-section every subdivideLength metres.
      const auto &nodes = w.nodes;
      float along = 0, previous[3] = {};
      bool first = true;
      for (size_t k = 0; k + 1 < nodes.size(); ++k) {
        const auto &a = nodes[k ? k - 1 : 0], &b = nodes[k], &c = nodes[k + 1],
                   &d = nodes[std::min(k + 2, nodes.size() - 1)];
        const float span = std::sqrt((c[0] - b[0]) * (c[0] - b[0]) + (c[1] - b[1]) * (c[1] - b[1]) + (c[2] - b[2]) * (c[2] - b[2]));
        const int steps = std::max(1, int(std::ceil(span / w.subdivideLength)));
        for (int i = (k == 0 ? 0 : 1); i <= steps; ++i) {
          const float t = float(i) / steps;
          const auto p = catmullRom(a, b, c, d, t);
          // The tangent by a small step along the spline.
          const auto q = catmullRom(a, b, c, d, std::min(t + 0.01f, 1.0f));
          const auto o = catmullRom(a, b, c, d, std::max(t - 0.01f, 0.0f));
          float tangent[3] = {q[0] - o[0], q[1] - o[1], q[2] - o[2]};
          float n[3] = {p[5], p[6], p[7]};
          float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
          if (nl < 1e-6f)
            n[0] = 0, n[1] = 0, n[2] = 1, nl = 1;
          for (float &x : n)
            x /= nl;
          float side[3] = {tangent[1] * n[2] - tangent[2] * n[1], tangent[2] * n[0] - tangent[0] * n[2],
                           tangent[0] * n[1] - tangent[1] * n[0]};
          const float sl = std::max(std::sqrt(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]), 1e-6f);
          for (float &x : side)
            x /= sl;
          if (!first)
            along += std::sqrt((p[0] - previous[0]) * (p[0] - previous[0]) + (p[1] - previous[1]) * (p[1] - previous[1]) +
                               (p[2] - previous[2]) * (p[2] - previous[2]));
          first = false;
          std::memcpy(previous, p.data(), sizeof(previous));
          const float half = std::max(p[3], 0.1f) * 0.5f;
          // u across (left edge 0), v along the flow.
          vertex(p[0] - side[0] * half, p[1] - side[1] * half, p[2] - side[2] * half, 0, along, n);
          vertex(p[0] + side[0] * half, p[1] + side[1] * half, p[2] + side[2] * half, 2 * half, along, n);
          volume.river.push_back({p[0], p[1], p[2], half, std::max(p[4], 0.1f)});
        }
      }
      for (uint32_t i = 0; i + 3 < s.vertices.size(); i += 2)
        s.indices.insert(s.indices.end(), {i, i + 1, i + 3, i, i + 3, i + 2});
    }
    if (s.indices.empty() || !materialHash)
      continue;
    item.materialHashes.push_back(materialHash);
    item.surfaces.push_back(std::move(s));
    item.instances.push_back(scene::Transform{});
    item.doubleSided = true;
    push(*shared, std::move(item));
    shoreWaters.push_back({&w, volume});
    std::lock_guard<std::mutex> guard(shared->lock);
    shared->waters.push_back(std::move(volume));
  }
  if (!level.waters.empty())
    log("world: %zu bodies of water%s", level.waters.size(), waterEnabled ? "" : " (off: BEAMPT_WATER=0)");
  buildShore(*shared, preparer, shoreWaters, shoreTriangles, wetMaxDepth);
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
  std::unordered_map<std::string, uint64_t> cutTriangles;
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
  // Baked cells in three bands of distance (LOD): near, from 100 m and from
  // 300 m (to the cell's near side); in each, every shape at its level for
  // the band's nearest distance.
  static const float bandFrom[3] = {0, 100, 300};
  struct Cell {
    std::vector<uint64_t> materials; // in first-use order
    std::unordered_map<uint64_t, mesh::Surface> surfaces;
  };
  struct BandedCell {
    Cell bands[3];
    bool varies = false; // a band differs from the nearest
    double z = 0;
    size_t count = 0;
  };
  std::map<std::pair<int32_t, int32_t>, BandedCell> cells;
  size_t bakedInstances = 0;
  auto bakeInto = [&](Cell &cell, const std::vector<mesh::Surface> &surfaces, const std::vector<uint64_t> &hashes,
                      const scene::Transform &t) {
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
    for (size_t i = 0; i < surfaces.size(); ++i) {
      const auto &src = surfaces[i];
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
  };
  // A shape's surfaces and material hashes at each of its levels.
  struct Levels {
    std::vector<const std::vector<mesh::Surface> *> surfaces;
    std::vector<std::vector<uint64_t>> hashes;
  };
  auto levelsOf = [&](const shape::Shape &shape, const std::vector<uint64_t> &topHashes) {
    Levels l;
    l.surfaces.push_back(&shape.surfaces);
    l.hashes.push_back(topHashes);
    for (const auto &level : shape.lower) {
      l.surfaces.push_back(&level.surfaces);
      std::vector<uint64_t> hashes;
      for (const auto &surf : level.surfaces)
        hashes.push_back(material(surf.material, false));
      l.hashes.push_back(std::move(hashes));
    }
    return l;
  };
  auto bake = [&](const shape::Shape &shape, const std::vector<uint64_t> &hashes,
                  const std::vector<scene::Transform> &instances) {
    const Levels levels = levelsOf(shape, hashes);
    for (const auto &t : instances) {
      const auto key = std::make_pair(int32_t(std::floor(t.m[0][3] / bakeCell)), int32_t(std::floor(t.m[1][3] / bakeCell)));
      BandedCell &cell = cells[key];
      ++bakedInstances;
      cell.z += t.m[2][3];
      ++cell.count;
      float centre[3], diameter;
      placementOf(shape, t, centre, diameter);
      const auto thresholds = lodEnabled() ? shapeThresholds(shape, diameter) : std::vector<float>{};
      for (int band = 0; band < 3; ++band) {
        const uint32_t level = levelAt(thresholds, bandFrom[band]);
        cell.varies = cell.varies || level != 0;
        bakeInto(cell.bands[band], *levels.surfaces[level], levels.hashes[level], t);
      }
    }
  };
  uint32_t nextLodGroup = 1;
  size_t lodShapes = 0, lodPlacements = 0;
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
    for (auto &surf : shape.surfaces) {
      item.materialHashes.push_back(material(surf.material, false));
      // (Diagnostics: the triangles drawn blended or alpha tested.)
      if (const materials::Material *m = library.find(surf.material); m && (m->translucent || m->alphaTest))
        cutTriangles[(m->translucent ? "blended " : "cut ") + surf.material] +=
            uint64_t(surf.indices.size() / 3) * byShape[path].size();
    }
    triangles += uint64_t(shape.triangles) * byShape[path].size();
    if (shape.triangles <= bakeLimit) {
      bake(shape, item.materialHashes, byShape[path]);
    } else if (!lodEnabled() || shape.lower.empty()) {
      item.surfaces = std::move(shape.surfaces);
      item.instances = std::move(byShape[path]);
      push(*shared, std::move(item));
    } else {
      // An instance per level, the level its size on screen calls for shown.
      const Levels levels = levelsOf(shape, item.materialHashes);
      LodGroupItem group;
      group.id = nextLodGroup++;
      group.levels = uint32_t(levels.surfaces.size());
      for (const auto *surfaces : levels.surfaces)
        group.empty.push_back(surfaces->empty());
      for (const auto &t : byShape[path]) {
        LodPlacement placement;
        float diameter;
        placementOf(shape, t, placement.centre, diameter);
        placement.thresholds = shapeThresholds(shape, diameter);
        group.placements.push_back(std::move(placement));
      }
      ++lodShapes;
      lodPlacements += group.placements.size();
      const uint32_t id = group.id;
      push(*shared, std::move(group));
      for (uint32_t level = 0; level < levels.surfaces.size(); ++level) {
        if (levels.surfaces[level]->empty())
          continue;
        MeshItem lod;
        lod.hash = fnv(path + "#L" + std::to_string(level));
        lod.surfaces = *levels.surfaces[level];
        lod.materialHashes = levels.hashes[level];
        lod.instances = byShape[path];
        lod.lodGroup = id;
        lod.lodLevel = level;
        push(*shared, std::move(lod));
      }
    }
    if (++loaded % 100 == 0)
      setStatus(*shared, "level " + level.name + ": " + std::to_string(loaded) + "/" + std::to_string(order.size()) +
                             " shapes read");
  }
  {
    std::vector<std::pair<uint64_t, std::string>> sorted;
    for (const auto &[name, count] : cutTriangles)
      sorted.push_back({count, name});
    std::sort(sorted.rbegin(), sorted.rend());
    for (size_t i = 0; i < sorted.size() && i < 10; ++i)
      log("world: %llu triangles %s", static_cast<unsigned long long>(sorted[i].first), sorted[i].second.c_str());
  }
  size_t bakedSurfaces = 0, bandedCells = 0;
  uint64_t bandTriangles[3] = {};
  for (auto &[key, cell] : cells) {
    if (cancelled(generation))
      return;
    const std::string name = levelDir + "#cell" + std::to_string(key.first) + "," + std::to_string(key.second);
    auto meshOf = [&](Cell &band, const std::string &hashName) {
      MeshItem item;
      item.hash = fnv(hashName);
      for (uint64_t hash : band.materials) {
        item.materialHashes.push_back(hash);
        item.surfaces.push_back(std::move(band.surfaces[hash]));
      }
      item.instances.push_back(scene::Transform{});
      return item;
    };
    for (int band = 0; band < 3; ++band)
      for (const auto &[hash, surface] : cell.bands[band].surfaces)
        bandTriangles[band] += surface.indices.size() / 3;
    if (!cell.varies) {
      MeshItem item = meshOf(cell.bands[0], name);
      bakedSurfaces += item.surfaces.size();
      push(*shared, std::move(item));
      continue;
    }
    // Three bands, by the distance to the cell's near side.
    ++bandedCells;
    LodGroupItem group;
    group.id = nextLodGroup++;
    group.levels = 3;
    LodPlacement placement;
    placement.centre[0] = (key.first + 0.5f) * bakeCell;
    placement.centre[1] = (key.second + 0.5f) * bakeCell;
    placement.centre[2] = float(cell.z / std::max<size_t>(cell.count, 1));
    placement.slack = bakeCell * 0.7072f;
    placement.thresholds = {bandFrom[1], bandFrom[2]};
    group.placements.push_back(placement);
    for (int band = 0; band < 3; ++band)
      group.empty.push_back(cell.bands[band].surfaces.empty());
    const uint32_t id = group.id;
    push(*shared, std::move(group));
    for (int band = 0; band < 3; ++band) {
      if (cell.bands[band].surfaces.empty())
        continue;
      MeshItem item = meshOf(cell.bands[band], name + "#B" + std::to_string(band));
      bakedSurfaces += item.surfaces.size();
      item.lodGroup = id;
      item.lodLevel = uint32_t(band);
      push(*shared, std::move(item));
    }
  }
  log("world: LOD: %zu shapes with levels (%zu placements), %zu of %zu cells banded; baked triangles near %llu, "
      "from %.0f m %llu, from %.0f m %llu%s",
      lodShapes, lodPlacements, bandedCells, cells.size(), static_cast<unsigned long long>(bandTriangles[0]), bandFrom[1],
      static_cast<unsigned long long>(bandTriangles[1]), bandFrom[2], static_cast<unsigned long long>(bandTriangles[2]),
      lodEnabled() ? "" : " (off: BEAMPT_LOD=0)");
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
      // Sheets with coverage in their vertices' alpha; elsewhere white.
      hv.color = (m.sheet == MeshItem::Sheet::Wet || m.sheet == MeshItem::Sheet::Foam) ? s.vertices[v].color
                                                                                       : 0xFFFFFFFF;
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
  // Wet ground: the vertices' alpha alone.
  remixapi_InstanceInfoBlendEXT wetBlend = overlayBlend;
  wetBlend.textureAlphaOperation = 1; // select argument 1
  wetBlend.textureAlphaArg1Source = 2; // vertex
  // Foam: the texture's alpha times the vertices', times 4.
  remixapi_InstanceInfoBlendEXT foamBlend = overlayBlend;
  foamBlend.textureAlphaOperation = 5; // modulate 4x
  foamBlend.textureAlphaArg1Source = 1; // texture
  foamBlend.textureAlphaArg2Source = 2; // vertex
  std::vector<remixapi_InstanceInfo> infos(m.instances.size());
  for (size_t i = 0; i < m.instances.size(); ++i) {
    remixapi_InstanceInfo &inst = infos[i];
    inst = {};
    inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst.mesh = mesh;
    std::memcpy(inst.transform.matrix, m.instances[i].m, sizeof(inst.transform.matrix));
    inst.doubleSided = m.doubleSided;
    if (m.sheet == MeshItem::Sheet::TerrainLayer || m.sheet == MeshItem::Sheet::Wet) {
      // Coverage: the material's alone (its modulation's alpha shaped by its
      // blend mask) or the vertices', blended over the terrain below (on its
      // triangles: a decal).
      inst.pNext = m.sheet == MeshItem::Sheet::Wet ? &wetBlend : &overlayBlend;
      inst.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC | REMIXAPI_INSTANCE_CATEGORY_BIT_TERRAIN;
    } else if (m.sheet == MeshItem::Sheet::Foam) {
      inst.pNext = &foamBlend;
    }
  }
  std::vector<uint64_t> handles(infos.size());
  if (add(infos.data(), uint32_t(infos.size()), handles.data()) == REMIXAPI_ERROR_CODE_SUCCESS) {
    g_live.instances.insert(g_live.instances.end(), handles.begin(), handles.end());
    // A detail level: its placements' instances, hidden where another level
    // is shown.
    if (m.lodGroup) {
      const auto group = g_live.lodGroups.find(m.lodGroup);
      if (group != g_live.lodGroups.end()) {
        std::vector<remixapi_SceneInstanceChangeEXT> hide;
        for (size_t i = 0; i < handles.size() && i < group->second.placements.size(); ++i) {
          auto &placement = group->second.placements[i];
          if (m.lodLevel < placement.handles.size())
            placement.handles[m.lodLevel] = handles[i];
          if (placement.current != m.lodLevel) {
            remixapi_SceneInstanceChangeEXT change = {};
            change.instance = handles[i];
            change.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
            change.visible = 0;
            hide.push_back(change);
          }
        }
        static const auto changeInstances =
            sceneFunction<PFN_remixapi_ChangeSceneInstancesEXT>("remixapi_ChangeSceneInstancesEXT");
        if (changeInstances && !hide.empty())
          changeInstances(hide.data(), uint32_t(hide.size()));
      }
    }
  } else {
    log("world: AddSceneInstancesEXT refused %zu instances", infos.size());
  }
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

remixapi_MeshHandle createDynamicMesh(remixapi_Interface &api, uint64_t hash, const std::vector<float> &positions,
                                      const std::vector<float> &normals, const std::vector<float> &texcoords,
                                      const std::vector<uint32_t> &indices, remixapi_MaterialHandle material) {
  const size_t count = positions.size() / 3;
  std::vector<remixapi_HardcodedVertex> vertices(count);
  for (size_t v = 0; v < count; ++v) {
    remixapi_HardcodedVertex hv = {};
    std::memcpy(hv.position, &positions[v * 3], sizeof(hv.position));
    if (!normals.empty())
      std::memcpy(hv.normal, &normals[v * 3], sizeof(hv.normal));
    else
      hv.normal[2] = 1;
    std::memcpy(hv.texcoord, &texcoords[v * 2], sizeof(hv.texcoord));
    hv.color = 0xFFFFFFFF;
    vertices[v] = hv;
  }
  remixapi_MeshInfoSurfaceTriangles tri = {};
  tri.vertices_values = vertices.data();
  tri.vertices_count = vertices.size();
  tri.indices_values = indices.data();
  tri.indices_count = indices.size();
  tri.material = material;
  remixapi_MeshInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  info.hash = hash;
  info.surfaces_values = &tri;
  info.surfaces_count = 1;
  remixapi_MeshHandle mesh = nullptr;
  if (api.CreateMesh(&info, &mesh) != REMIXAPI_ERROR_CODE_SUCCESS) {
    log("world: CreateMesh failed (ocean)");
    return nullptr;
  }
  return mesh;
}

// The grid's and the ring's vertices for a camera (BeamNG's undulation:
// waterV.hlsl). Returns whether every wave height is zero.
bool oceanVertices(Live::Ocean &o, const float eye[3], float seconds, const float centre[2]) {
  const OceanItem &it = o.item;
  const uint32_t n = o.n;
  const float half = n * o.spacing * 0.5f;
  const float minDist = std::min(15.0f, it.undulateMaxDist), maxDist = it.undulateMaxDist;
  bool flat = true;
  for (uint32_t j = 0; j <= n; ++j)
    for (uint32_t i = 0; i <= n; ++i) {
      const size_t v = size_t(j) * (n + 1) + i;
      const float x = centre[0] - half + i * o.spacing, y = centre[1] - half + j * o.spacing;
      const float dx = x - eye[0], dy = y - eye[1], dz = it.z - eye[2];
      const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
      // Within the ring's hole the edge stays flat: the grid meets it there.
      const bool edge = i == 0 || j == 0 || i == n || j == n;
      const float fade =
          edge ? 0 : 1 - std::max(0.0f, std::min(maxDist, distance) - minDist) / std::max(maxDist - minDist, 1e-5f);
      float h = 0, gx = 0, gy = 0;
      if (fade > 0)
        for (const auto &w : it.waves) {
          const float a = w.magnitude * it.waveMagnitude * fade;
          const float phase = seconds * w.speed + x * w.direction[0] + y * w.direction[1];
          h += a * std::sin(phase);
          const float c = a * std::cos(phase);
          gx += c * w.direction[0];
          gy += c * w.direction[1];
        }
      flat = flat && h == 0;
      o.positions[v * 3 + 0] = x;
      o.positions[v * 3 + 1] = y;
      o.positions[v * 3 + 2] = it.z + h;
      const float l = std::sqrt(gx * gx + gy * gy + 1);
      o.normals[v * 3 + 0] = -gx / l;
      o.normals[v * 3 + 1] = -gy / l;
      o.normals[v * 3 + 2] = 1 / l;
      o.texcoords[v * 2 + 0] = (x - it.centre[0]) / it.metresPerUv;
      o.texcoords[v * 2 + 1] = (y - it.centre[1]) / it.metresPerUv;
    }
  // The ring: x and y lines at the far edges and the grid's edges.
  constexpr float extent = 20000;
  const float xs[4] = {it.centre[0] - extent, centre[0] - half, centre[0] + half, it.centre[0] + extent};
  const float ys[4] = {it.centre[1] - extent, centre[1] - half, centre[1] + half, it.centre[1] + extent};
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) {
      const int v = j * 4 + i;
      o.ringPositions[v * 3 + 0] = xs[i];
      o.ringPositions[v * 3 + 1] = ys[j];
      o.ringPositions[v * 3 + 2] = it.z;
      o.ringTexcoords[v * 2 + 0] = (xs[i] - it.centre[0]) / it.metresPerUv;
      o.ringTexcoords[v * 2 + 1] = (ys[j] - it.centre[1]) / it.metresPerUv;
    }
  return flat;
}

void createOcean(remixapi_Interface &api, const OceanItem &item) {
  auto o = std::make_unique<Live::Ocean>();
  o->item = item;
  static const uint32_t grid = [] {
    char v[16];
    const int g = GetEnvironmentVariableA("BEAMPT_WAVE_GRID", v, sizeof(v)) ? std::atoi(v) : 160;
    return uint32_t(std::clamp(g, 16, 512));
  }();
  o->n = grid;
  // The grid reaches past undulateMaxDist, where the waves are gone.
  o->spacing = std::max(0.2f, 2 * item.undulateMaxDist * 1.1f / grid);
  const size_t count = size_t(grid + 1) * (grid + 1);
  o->positions.resize(count * 3);
  o->normals.resize(count * 3);
  o->texcoords.resize(count * 2);
  o->ringPositions.resize(16 * 3);
  o->ringTexcoords.resize(16 * 2);
  o->start = std::chrono::steady_clock::now();
  float eye[3];
  {
    std::lock_guard<std::mutex> guard(g_viewerLock);
    std::memcpy(eye, g_viewer, sizeof(eye));
  }
  const float centre[2] = {std::round(eye[0] / o->spacing) * o->spacing, std::round(eye[1] / o->spacing) * o->spacing};
  oceanVertices(*o, eye, 0, centre);
  std::vector<uint32_t> indices;
  indices.reserve(size_t(grid) * grid * 6);
  for (uint32_t j = 0; j < grid; ++j)
    for (uint32_t i = 0; i < grid; ++i) {
      const uint32_t a = j * (grid + 1) + i;
      indices.insert(indices.end(), {a, a + 1, a + grid + 2, a, a + grid + 2, a + grid + 1});
    }
  std::vector<uint32_t> ringIndices;
  for (uint32_t j = 0; j < 3; ++j)
    for (uint32_t i = 0; i < 3; ++i) {
      if (i == 1 && j == 1)
        continue; // the grid's hole
      const uint32_t a = j * 4 + i;
      ringIndices.insert(ringIndices.end(), {a, a + 1, a + 5, a, a + 5, a + 4});
    }
  const remixapi_MaterialHandle material = g_live.cache.material(item.material);
  const remixapi_MaterialHandle use = material ? material : g_live.fallback;
  o->waves = createDynamicMesh(api, 0x4F4345414E57ull, o->positions, o->normals, o->texcoords, indices, use);
  o->ring = createDynamicMesh(api, 0x4F4345414E52ull, o->ringPositions, {}, o->ringTexcoords, ringIndices, use);
  std::memcpy(o->lastCentre, centre, sizeof(centre));
  g_live.triangles += indices.size() / 3 + ringIndices.size() / 3;
  log("world: ocean at %.1f m: %u x %u wave grid every %.2f m (waves %.3f %.3f %.3f m, to %.0f m)", item.z, grid, grid,
      o->spacing, item.waves[0].magnitude * item.waveMagnitude, item.waves[1].magnitude * item.waveMagnitude,
      item.waves[2].magnitude * item.waveMagnitude, item.undulateMaxDist);
  g_live.ocean = std::move(o);
}

// Every frame: the waves round the camera, then both meshes drawn.
void updateOcean(remixapi_Interface &api) {
  auto &o = g_live.ocean;
  if (!o || !o->waves || !o->ring)
    return;
  static const auto updateMesh = sceneFunction<PFN_remixapi_UpdateMeshVerticesEXT>("remixapi_UpdateMeshVerticesEXT");
  float eye[3];
  {
    std::lock_guard<std::mutex> guard(g_viewerLock);
    std::memcpy(eye, g_viewer, sizeof(eye));
  }
  const float centre[2] = {std::round(eye[0] / o->spacing) * o->spacing, std::round(eye[1] / o->spacing) * o->spacing};
  const bool moved = centre[0] != o->lastCentre[0] || centre[1] != o->lastCentre[1];
  // Above the waves' reach the grid is flat: updated only when it moves.
  const bool reach = std::fabs(eye[2] - o->item.z) < o->item.undulateMaxDist;
  if (updateMesh && (moved || reach || !o->lastFlat)) {
    const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - o->start).count();
    o->lastFlat = oceanVertices(*o, eye, std::fmod(seconds, 3600.0f), centre);
    const remixapi_MeshVerticesEXT grid = {0, uint32_t(o->positions.size() / 3), o->positions.data(),
                                           o->normals.data(), o->texcoords.data()};
    updateMesh(o->waves, 1, &grid);
    if (moved) {
      const remixapi_MeshVerticesEXT ring = {0, 16, o->ringPositions.data(), nullptr, o->ringTexcoords.data()};
      updateMesh(o->ring, 1, &ring);
    }
    std::memcpy(o->lastCentre, centre, sizeof(centre));
  }
  for (const remixapi_MeshHandle mesh : {o->waves, o->ring}) {
    remixapi_InstanceInfo inst = {};
    inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst.mesh = mesh;
    inst.transform.matrix[0][0] = inst.transform.matrix[1][1] = inst.transform.matrix[2][2] = 1;
    inst.doubleSided = true;
    api.DrawInstance(&inst);
  }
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
  if (g_live.ocean) {
    if (g_live.ocean->waves)
      api.DestroyMesh(g_live.ocean->waves);
    if (g_live.ocean->ring)
      api.DestroyMesh(g_live.ocean->ring);
  }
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


void viewer(float eye[3]) {
  std::lock_guard<std::mutex> guard(g_viewerLock);
  std::memcpy(eye, g_viewer, sizeof(g_viewer));
}

float lodDistance(const LodPlacement &p, const float eye[3]) {
  const float dx = eye[0] - p.centre[0], dy = eye[1] - p.centre[1], dz = eye[2] - p.centre[2];
  return std::max(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - p.slack);
}

void createLodGroup(LodGroupItem &item) {
  float eye[3];
  viewer(eye);
  auto &group = g_live.lodGroups[item.id];
  group.levels = item.levels;
  group.empty = std::move(item.empty);
  group.placements.reserve(item.placements.size());
  for (auto &p : item.placements) {
    Live::LodLive live;
    live.current = levelAt(p.thresholds, lodDistance(p, eye));
    live.placement = std::move(p);
    live.handles.assign(group.levels, 0);
    group.placements.push_back(std::move(live));
  }
}

// Every 4th frame: each placement's level for the camera's distance, 5% past
// a boundary before it changes back (no flicker at a boundary).
void updateLods() {
  if (g_live.lodGroups.empty() || g_live.lodFrame++ % 4 != 0)
    return;
  static const auto changeInstances =
      sceneFunction<PFN_remixapi_ChangeSceneInstancesEXT>("remixapi_ChangeSceneInstancesEXT");
  if (!changeInstances)
    return;
  float eye[3];
  viewer(eye);
  std::vector<remixapi_SceneInstanceChangeEXT> changes;
  auto visibility = [&](uint64_t handle, bool visible) {
    if (!handle)
      return;
    remixapi_SceneInstanceChangeEXT change = {};
    change.instance = handle;
    change.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
    change.visible = visible;
    changes.push_back(change);
  };
  for (auto &[id, group] : g_live.lodGroups)
    for (auto &p : group.placements) {
      const float d = lodDistance(p.placement, eye);
      const auto &t = p.placement.thresholds;
      uint32_t level = p.current;
      while (level < t.size() && d > t[level] * 1.05f)
        ++level;
      while (level > 0 && d < t[level - 1] * 0.95f)
        --level;
      if (level == p.current || level >= group.levels)
        continue;
      // Not created yet (still loading): the shown level stays.
      if (!group.empty[level] && !p.handles[level])
        continue;
      visibility(p.handles[p.current], false);
      visibility(p.handles[level], true);
      p.current = level;
      ++g_live.lodSwitches;
    }
  if (!changes.empty())
    changeInstances(changes.data(), uint32_t(changes.size()));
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
    else if (auto *group = std::get_if<LodGroupItem>(&item))
      createLodGroup(*group);
    else if (auto *ocean = std::get_if<OceanItem>(&item)) {
      if (!g_live.fallback)
        g_live.fallback = g_live.cache.createMaterial(api, 0xBEA3F00Dull, nullptr);
      createOcean(api, *ocean);
    }
    if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budgetMs)
      break;
  }
  updateOcean(api);
  updateLods();
  // Lights are drawn every frame; the NUMOS sky, while it renders, lights the
  // scene with its own sun or moon.
  if (g_live.sunLight && !sky::rendering())
    api.DrawLightInstance(g_live.sunLight);
  g_liveTextures = g_live.cache.textureCount();
  g_liveMaterials = g_live.cache.materialCount();
  g_liveMeshes = g_live.meshes.size();
  g_liveInstances = g_live.instances.size();
  g_liveTriangles = g_live.triangles;
  g_liveLodSwitches = g_live.lodSwitches;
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

void setViewer(const float position[3]) {
  std::lock_guard<std::mutex> guard(g_viewerLock);
  std::memcpy(g_viewer, position, sizeof(g_viewer));
}

bool waterAt(const float eye[3], float color[3], float &fogEnd) {
  std::shared_ptr<Shared> current;
  {
    std::lock_guard<std::mutex> guard(g_requestLock);
    current = g_current;
  }
  if (!current)
    return false;
  std::lock_guard<std::mutex> guard(current->lock);
  for (const auto &w : current->waters) {
    bool inside = false;
    if (w.kind == scene::Water::Kind::Plane) {
      inside = eye[2] < w.z;
    } else if (w.kind == scene::Water::Kind::Block) {
      float p[3];
      w.toLocal.apply(eye, p);
      inside = std::fabs(p[0]) <= 0.5f && std::fabs(p[1]) <= 0.5f && p[2] <= 0 && p[2] >= -1;
    } else {
      for (size_t i = 0; i + 1 < w.river.size() && !inside; ++i) {
        const auto &a = w.river[i], &b = w.river[i + 1];
        const float dx = b[0] - a[0], dy = b[1] - a[1], length2 = dx * dx + dy * dy;
        const float t = length2 > 0 ? std::clamp(((eye[0] - a[0]) * dx + (eye[1] - a[1]) * dy) / length2, 0.0f, 1.0f) : 0;
        const float x = a[0] + dx * t - eye[0], y = a[1] + dy * t - eye[1];
        const float half = a[3] + (b[3] - a[3]) * t, z = a[2] + (b[2] - a[2]) * t, depth = a[4] + (b[4] - a[4]) * t;
        inside = x * x + y * y <= half * half && eye[2] < z && eye[2] > z - depth;
      }
    }
    if (inside) {
      std::memcpy(color, w.medium.color, 3 * sizeof(float));
      fogEnd = w.medium.fogEnd;
      return true;
    }
  }
  return false;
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
  char tail[200];
  std::snprintf(tail, sizeof(tail),
                " | live: %zu textures, %zu materials, %zu meshes, %zu instances, %llu tris; %zu queued; %llu LOD switches",
                g_liveTextures.load(), g_liveMaterials.load(), g_liveMeshes.load(), g_liveInstances.load(),
                static_cast<unsigned long long>(g_liveTriangles.load()), queued,
                static_cast<unsigned long long>(g_liveLodSwitches.load()));
  return s + tail;
}

} // namespace beampt::world
