#include "host/vehicles.h"
#include "host/log.h"

#include <windows.h>

#include <remix/remix_native_ext.h>

#include "host/remix_assets.h"
#include "level/materials.h"
#include "level/vfs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <thread>
#include <variant>
#include <cstring>
#include <array>
#include <map>
#include <set>
#include <cwchar>
#include <mutex>
#include <unordered_map>

namespace beampt::vehicles {
namespace {

// A vehicle's materials, prepared on a worker thread (file reads, texture
// decoding) and handed to the render thread through `queue`.
struct Job {
  std::mutex lock;
  std::deque<std::variant<assets::TextureData, assets::MaterialData>> queue;
  std::vector<uint64_t> byMaterialId; // material id -> material hash (0: unknown); valid once done
  std::atomic<bool> done{false};
  size_t found = 0, missing = 0;
};

std::string g_installDir;

// Light cookies (spot lights' projected textures), read and decoded on a
// worker thread like a vehicle's materials; by virtual path.
struct CookieJob {
  std::mutex lock;
  std::deque<assets::TextureData> queue;
  std::map<std::string, uint64_t> hashes; // path -> texture hash (0: missing)
};
std::mutex g_cookieLock;
std::map<std::string, uint64_t> g_cookies; // created on the render thread: path -> hash (0: missing)
std::set<std::string> g_cookiesAsked;
std::vector<std::shared_ptr<CookieJob>> g_cookieJobs;

// One file system for every vehicle (reads are thread safe), mounted once.
std::shared_ptr<vfs::FileSystem> fileSystem() {
  static std::shared_ptr<vfs::FileSystem> fs;
  static std::once_flag once;
  std::call_once(once, [] {
    fs = std::make_shared<vfs::FileSystem>();
    fs->mountInstall(g_installDir);
    if (const char *local = std::getenv("LOCALAPPDATA"))
      fs->mountLoose(std::string(local) + "/BeamNG/BeamNG.drive/current");
  });
  return fs;
}

// The material definitions a model sees: vehicles/common, then its own folder.
std::shared_ptr<materials::Library> library(const std::string &model) {
  static std::mutex lock;
  static std::map<std::string, std::shared_ptr<materials::Library>> byModel;
  std::lock_guard<std::mutex> g(lock);
  auto &lib = byModel[model];
  if (!lib) {
    lib = std::make_shared<materials::Library>();
    std::vector<std::string> dirs = {"/vehicles/common/"};
    if (!model.empty())
      dirs.push_back(model);
    lib->load(*fileSystem(), dirs);
  }
  return lib;
}

void prepare(std::shared_ptr<Job> job, int id, std::string model, std::vector<std::string> names, Paints paints) {
  const auto t0 = std::chrono::steady_clock::now();
  auto fs = fileSystem();
  auto lib = library(model);
  assets::Preparer preparer(
      *fs, *lib,
      [&](assets::TextureData &&t) {
        std::lock_guard<std::mutex> g(job->lock);
        job->queue.emplace_back(std::move(t));
      },
      [&](assets::MaterialData &&m) {
        std::lock_guard<std::mutex> g(job->lock);
        job->queue.emplace_back(std::move(m));
      },
      "vehicles");
  // Paint variants are per vehicle and paint.
  const uint64_t salt = assets::fnv(std::string_view(reinterpret_cast<const char *>(paints.data()), sizeof(paints)),
                                    assets::fnv(std::to_string(id) + model, 0x5041494E54ull));
  std::vector<uint64_t> hashes(names.size(), 0);
  for (size_t i = 0; i < names.size(); ++i) {
    // "name@first,second": the mesh's texture coordinates per metre where it uses the material.
    std::string name = names[i];
    float density[2] = {0, 0};
    if (const size_t at = name.rfind('@'); at != std::string::npos) {
      std::sscanf(name.c_str() + at + 1, "%f,%f", &density[0], &density[1]);
      name.resize(at);
    }
    hashes[i] = preparer.material(name, false, salt, paints.data(), density);
    (hashes[i] ? job->found : job->missing)++;
  }
  {
    std::lock_guard<std::mutex> g(job->lock);
    job->byMaterialId = std::move(hashes);
  }
  job->done = true;
  log("vehicles: vehicle %d (%s): %zu of %zu materials found, %zu textures, prepared in %.1f s", id, model.c_str(),
      job->found, job->found + job->missing, preparer.textureCount(),
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}

// What the bridge received for one vehicle.
struct Incoming {
  std::string model;
  std::vector<std::string> materialNames;
  Paints paints;
  std::shared_ptr<Job> job;
  std::vector<Primitive> primitives;
  uint32_t vertexCount = 0, indexCount = 0;
  std::vector<float> positions, normals, texcoords;
  std::vector<uint32_t> indices;
  float position[3] = {};
  float forward[3] = {0, -1, 0}, up[3] = {0, 0, 1}; // pose when the readback was requested
  float livePosition[3] = {}, liveForward[3] = {0, -1, 0}, liveUp[3] = {0, 0, 1};
  bool hasLive = false;
  uint32_t seq = 0;
  std::vector<LightDef> lightDefs;
  uint64_t materials = 0;  // bumped when switching primitives change material
  std::vector<LitLight> lit;
  uint64_t topology = 0;  // bumped when vertex/index counts or primitives change
  uint64_t geometry = 0;  // bumped per readback
  bool hasNormals = false;
};

std::mutex g_lock;
std::map<int, Incoming> g_incoming;
uint64_t g_copyFaults = 0;

// Render-thread state.
struct Surface {
  uint32_t material;
  int primitive = -1;      // a switching primitive's own surface (else -1: the material's)
  uint32_t shown = 0;      // the material id it shows
  remixapi_MeshHandle mesh = nullptr;
  uint64_t instance = 0;
  std::vector<uint32_t> remap;   // surface vertex -> vehicle vertex
  std::vector<uint32_t> indices; // triangle indices into surface vertices
  std::vector<float> positions, normals, lastPositions;
};
struct Live {
  uint64_t topology = 0, geometry = 0, shownGeometry = ~0ull;
  std::vector<Surface> surfaces;
  const Job *builtWith = nullptr; // the job whose finished materials the mesh uses (null: placeholder)
  bool worldSpace = true; // vertices are world positions (else relative to the vehicle position)
  bool decided = false;
  float position[3] = {};
  float forward[3] = {0, -1, 0}, up[3] = {0, 0, 1}; // the shown shape's pose
  float livePosition[3] = {}, liveForward[3] = {0, -1, 0}, liveUp[3] = {0, 0, 1};
  bool hasLive = false;
  bool hasLastTransform = false;
  remixapi_Transform lastTransform = {};
  std::vector<remixapi_InstanceInfo> scratchAddInfos;
  std::vector<uint64_t> scratchAddHandles;
  std::vector<remixapi_SceneInstanceChangeEXT> scratchChanges;
  std::vector<uint64_t> scratchRemovals;
  uint64_t materials = 0;                  // the switched materials the surfaces show
  std::vector<remixapi_LightHandle> lights; // this frame's lit lights
};
std::map<int, Live> g_live;

// A vehicle frame's rotation (columns x, y, z): BeamNG vehicles face -Y, Z up.
void basis(const float f[3], const float u[3], float m[3][3]) {
  float y[3] = {-f[0], -f[1], -f[2]};
  float z[3] = {u[0], u[1], u[2]};
  auto normalize = [](float *a) {
    const float l = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (l > 1e-6f)
      for (int i = 0; i < 3; ++i)
        a[i] /= l;
  };
  normalize(y);
  normalize(z);
  float x[3] = {y[1] * z[2] - y[2] * z[1], y[2] * z[0] - y[0] * z[2], y[0] * z[1] - y[1] * z[0]};
  normalize(x);
  // Re-orthogonalise z.
  z[0] = x[1] * y[2] - x[2] * y[1];
  z[1] = x[2] * y[0] - x[0] * y[2];
  z[2] = x[0] * y[1] - x[1] * y[0];
  for (int r = 0; r < 3; ++r) {
    m[r][0] = x[r];
    m[r][1] = y[r];
    m[r][2] = z[r];
  }
}
remixapi_MaterialHandle g_paint = nullptr;
assets::Cache g_cache; // vehicle textures and materials
uint64_t g_updates = 0, g_rebuilds = 0, g_updateFailures = 0, g_switches = 0;

// Copies from an address the Lua bridge gave; false on an access fault
// (a stale address).
bool copyFrom(uint64_t address, void *dst, size_t bytes) {
  if (!address)
    return false;
  __try {
    std::memcpy(dst, reinterpret_cast<const void *>(address), bytes);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

template <class Fn> Fn nativeFunction(const char *name) {
  HMODULE remix = GetModuleHandleW(L"remix.dll");
  return remix ? reinterpret_cast<Fn>(GetProcAddress(remix, name)) : nullptr;
}

remixapi_MaterialHandle paint(remixapi_Interface &api) {
  if (g_paint)
    return g_paint;
  remixapi_MaterialInfoOpaqueEXT opaque = {};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {0.55f, 0.55f, 0.6f};
  opaque.opacityConstant = 1;
  opaque.roughnessConstant = 0.35f;
  opaque.metallicConstant = 0.3f;
  opaque.alphaTestType = 7;
  remixapi_MaterialInfoPbrEXT pbr = {};
  pbr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PBR_EXT;
  pbr.enabled = 1;
  opaque.pNext = &pbr;
  remixapi_MaterialInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  info.pNext = &opaque;
  info.hash = 0x5645484943ull;
  info.filterMode = 1;
  info.wrapModeU = info.wrapModeV = 1;
  if (api.CreateMaterial(&info, &g_paint) != REMIXAPI_ERROR_CODE_SUCCESS)
    g_paint = nullptr;
  return g_paint;
}

void destroyLights(remixapi_Interface &api, Live &live) {
  for (remixapi_LightHandle l : live.lights)
    if (l)
      api.DestroyLight(l);
  live.lights.clear();
}

void destroy(remixapi_Interface &api, Live &live) {
  destroyLights(api, live);
  static const auto remove = nativeFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  live.scratchRemovals.clear();
  for (Surface &s : live.surfaces) {
    if (s.instance)
      live.scratchRemovals.push_back(s.instance);
    s.instance = 0;
  }
  if (!live.scratchRemovals.empty() && remove)
    remove(live.scratchRemovals.data(), uint32_t(live.scratchRemovals.size()));
  for (Surface &s : live.surfaces) {
    if (s.mesh)
      api.DestroyMesh(s.mesh);
    s.mesh = nullptr;
  }
  live.hasLastTransform = false;
}

// Computes area-weighted smooth unit normals for `s` from `s.positions` and
// `s.indices` into `s.normals`. Set BEAMPT_ENGINE_NORMALS=1 to keep finite
// non-zero incoming engine normals where present.
void resolveSurfaceNormals(const Incoming &in, Surface &s) {
  static const bool useEngine = envFlag("BEAMPT_ENGINE_NORMALS", false);
  const size_t n = s.remap.size();
  s.normals.assign(n * 3, 0.0f);
  for (size_t t = 0; t + 2 < s.indices.size(); t += 3) {
    const uint32_t i0 = s.indices[t];
    const uint32_t i1 = s.indices[t + 1];
    const uint32_t i2 = s.indices[t + 2];
    if (i0 >= n || i1 >= n || i2 >= n)
      continue;
    const float *p0 = &s.positions[size_t(i0) * 3];
    const float *p1 = &s.positions[size_t(i1) * 3];
    const float *p2 = &s.positions[size_t(i2) * 3];
    const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
    const float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
    const float fn[3] = {
        e1[1] * e2[2] - e1[2] * e2[1],
        e1[2] * e2[0] - e1[0] * e2[2],
        e1[0] * e2[1] - e1[1] * e2[0],
    };
    if (!std::isfinite(fn[0]) || !std::isfinite(fn[1]) || !std::isfinite(fn[2]))
      continue;
    for (uint32_t idx : {i0, i1, i2}) {
      s.normals[size_t(idx) * 3 + 0] += fn[0];
      s.normals[size_t(idx) * 3 + 1] += fn[1];
      s.normals[size_t(idx) * 3 + 2] += fn[2];
    }
  }
  for (size_t k = 0; k < n; ++k) {
    float *dst = &s.normals[k * 3];
    if (useEngine && in.hasNormals && size_t(s.remap[k]) * 3 + 2 < in.normals.size()) {
      const float *src = &in.normals[size_t(s.remap[k]) * 3];
      if (std::isfinite(src[0]) && std::isfinite(src[1]) && std::isfinite(src[2])) {
        const float elen = std::sqrt(src[0] * src[0] + src[1] * src[1] + src[2] * src[2]);
        if (elen > 1e-12f) {
          dst[0] = src[0] / elen;
          dst[1] = src[1] / elen;
          dst[2] = src[2] / elen;
          continue;
        }
      }
    }
    const float len = std::sqrt(dst[0] * dst[0] + dst[1] * dst[1] + dst[2] * dst[2]);
    if (std::isfinite(len) && len > 1e-12f) {
      dst[0] /= len;
      dst[1] /= len;
      dst[2] /= len;
    } else {
      dst[0] = 0.0f;
      dst[1] = 0.0f;
      dst[2] = 1.0f;
    }
  }
}

// The material a surface shows: a switching primitive's current one.
uint32_t shownMaterial(const Incoming &in, const Surface &s) {
  if (s.primitive >= 0 && size_t(s.primitive) < in.primitives.size())
    return in.primitives[s.primitive].material;
  return s.material;
}

// (Re)creates surface i's mesh from its current vertices, with the material
// it shows; its instance is added again by update().
bool createSurfaceMesh(remixapi_Interface &api, int id, Live &live, const Incoming &in, size_t i) {
  static const auto remove = nativeFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  Surface &s = live.surfaces[i];
  if (s.instance && remove)
    remove(&s.instance, 1);
  s.instance = 0;
  if (s.mesh)
    api.DestroyMesh(s.mesh);
  s.mesh = nullptr;
  std::vector<remixapi_HardcodedVertex> verts(s.remap.size());
  for (size_t k = 0; k < s.remap.size(); ++k) {
    const uint32_t v = s.remap[k];
    remixapi_HardcodedVertex &hv = verts[k];
    hv = {};
    std::memcpy(hv.position, &s.positions[k * 3], sizeof(hv.position));
    std::memcpy(hv.normal, &s.normals[k * 3], sizeof(hv.normal));
    if (in.texcoords.size() >= size_t(in.vertexCount) * 2)
      std::memcpy(hv.texcoord, &in.texcoords[size_t(v) * 2], sizeof(hv.texcoord));
    hv.color = 0xFFFFFFFF;
  }
  remixapi_MeshInfoSurfaceTriangles surf = {};
  surf.vertices_values = verts.data();
  surf.vertices_count = verts.size();
  surf.indices_values = s.indices.data();
  surf.indices_count = s.indices.size();
  remixapi_MaterialHandle m = nullptr;
  if (in.job && in.job->done && s.shown < in.job->byMaterialId.size())
    if (const uint64_t hash = in.job->byMaterialId[s.shown])
      m = g_cache.material(hash);
  if (!m && s.shown != s.material && in.job && in.job->done && s.material < in.job->byMaterialId.size())
    if (const uint64_t hash = in.job->byMaterialId[s.material])
      m = g_cache.material(hash);
  surf.material = m ? m : paint(api);
  remixapi_MeshInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  info.hash = 0x56454800000000ull ^ (uint64_t(uint32_t(id)) * 0x9E3779B97F4A7C15ull) ^
              (uint64_t(i) * 0xBF58476D1CE4E5B9ull) ^ in.topology ^ (uint64_t(s.shown) << 40);
  info.surfaces_values = &surf;
  info.surfaces_count = 1;
  if (api.CreateMesh(&info, &s.mesh) != REMIXAPI_ERROR_CODE_SUCCESS) {
    s.mesh = nullptr;
    log("vehicles: CreateMesh failed for vehicle %d surface %zu", id, i);
    return false;
  }
  return true;
}

// Light props: BeamNG's brightness is candela / 5000 (jbeam/sections/meshs.lua);
// a sphere light's radiance is its intensity over its disc (pi r^2), in the
// units the sun uses (radiance 4 for BeamNG brightness 1: ~100 klx, so one
// unit of intensity is ~78,500 cd). BEAMPT_LIGHT_SCALE scales them all.
void drawLights(remixapi_Interface &api, int id, Live &live, const Incoming &in) {
  destroyLights(api, live);
  if (in.lit.empty())
    return;
  static const float scale = [] {
    char v[32];
    return GetEnvironmentVariableA("BEAMPT_LIGHT_SCALE", v, sizeof(v)) ? std::strtof(v, nullptr) : 1.0f;
  }();
  if (!(scale > 0))
    return;
  constexpr float pi = 3.14159265f, candelaPerUnit = 78500, candelaPerBrightness = 5000;
  static const bool cookies = envFlag("BEAMPT_LIGHT_COOKIES", true);
  // The cookie structs and their texture names live until the lights are created.
  std::vector<remixapi_LightInfoCookieEXT> cookieInfos(in.lit.size());
  std::vector<std::array<wchar_t, 32>> cookieNames(in.lit.size());
  std::vector<wchar_t *> cookiePaths(in.lit.size());
  for (size_t i = 0; i < in.lit.size(); ++i)
    cookiePaths[i] = cookieNames[i].data();
  size_t cookieCount = 0;
  for (const LitLight &l : in.lit) {
    const LightDef *def = nullptr;
    for (const LightDef &d : in.lightDefs)
      if (d.pid == l.pid) {
        def = &d;
        break;
      }
    if (!def)
      continue;
    const float radius = def->sourceRadius > 0 ? def->sourceRadius : 0.04f;
    const float intensity = def->brightness * l.scale * candelaPerBrightness / candelaPerUnit * scale;
    const float k = intensity / (pi * radius * radius);
    remixapi_LightInfoSphereEXT sphere = {};
    sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
    sphere.position = {l.position[0], l.position[1], l.position[2]};
    sphere.radius = radius;
    sphere.volumetricRadianceScale = 1;
    if (def->spot) {
      // Torque's spot angles are the whole cone; Remix shapes by the half angle,
      // softness the fraction of it that fades.
      const float d = std::sqrt(l.direction[0] * l.direction[0] + l.direction[1] * l.direction[1] +
                                l.direction[2] * l.direction[2]);
      const float outer = std::clamp(def->outerAngle, 1.0f, 179.0f);
      if (d > 1e-4f) {
        sphere.shaping_hasvalue = 1;
        sphere.shaping_value.direction = {l.direction[0] / d, l.direction[1] / d, l.direction[2] / d};
        sphere.shaping_value.coneAngleDegrees = outer * 0.5f;
        sphere.shaping_value.coneSoftness = std::clamp(1 - def->innerAngle / outer, 0.0f, 1.0f);
        sphere.shaping_value.focusExponent = 0;
        // The cookie (BeamNG's beam pattern) spans the spot's whole cone,
        // its top toward the prop's +Z.
        uint64_t cookie = 0;
        if (!def->cookie.empty()) {
          std::lock_guard<std::mutex> cg(g_cookieLock);
          if (auto it = g_cookies.find(def->cookie); it != g_cookies.end())
            cookie = it->second;
        }
        const float ud = l.up[0] * sphere.shaping_value.direction.x + l.up[1] * sphere.shaping_value.direction.y +
                         l.up[2] * sphere.shaping_value.direction.z;
        if (cookie && cookies && std::fabs(ud) < 0.99f) {
          std::swprintf(cookiePaths[cookieCount], 32, L"0x%llX", static_cast<unsigned long long>(cookie));
          remixapi_LightInfoCookieEXT &c = cookieInfos[cookieCount];
          c = {};
          c.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_COOKIE_EXT;
          c.texture = cookiePaths[cookieCount];
          c.up = {l.up[0], l.up[1], l.up[2]};
          c.fovDegrees = std::min(outer, 179.0f);
          c.pNext = sphere.pNext;
          sphere.pNext = &c;
          ++cookieCount;
        }
      }
    }
    remixapi_LightInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
    info.pNext = &sphere;
    info.hash = 0x4C49474854ull ^ (uint64_t(uint32_t(id)) << 24) ^ uint64_t(uint32_t(l.pid)) * 0x9E3779B97F4A7C15ull;
    info.radiance = {def->color[0] * k, def->color[1] * k, def->color[2] * k};
    remixapi_LightHandle handle = nullptr;
    if (api.CreateLight(&info, &handle) == REMIXAPI_ERROR_CODE_SUCCESS && handle) {
      live.lights.push_back(handle);
      api.DrawLightInstance(handle);
    }
  }
}

// One independent mesh per material surface so spinning wheels or deforming
// panels do not force BLAS refits/rebuilds on rigid body/interior surfaces.
bool build(remixapi_Interface &api, int id, Live &live, const Incoming &in) {
  destroy(api, live);
  live.surfaces.clear();
  live.builtWith = in.job && in.job->done ? in.job.get() : nullptr;
  // Surfaces by material; a switching primitive (a glow mesh's: the left
  // indicator's lens switches, the right's does not) has one of its own.
  auto keyOf = [&](size_t index) {
    const Primitive &p = in.primitives[index];
    return p.switches ? std::pair<int64_t, int>(-1, int(index)) : std::pair<int64_t, int>(p.material, -1);
  };
  std::map<std::pair<int64_t, int>, std::vector<uint32_t>> trianglesByMaterial; // key -> vertex indices
  // Coincident duplicate triangles (BeamNG layers some parts twice; its raster
  // passes resolve them, the path tracer z-fights): the first copy is kept.
  static const bool dedup = envFlag("BEAMPT_VEHICLE_DEDUP", true);
  std::map<std::pair<int64_t, int>, std::unordered_map<uint64_t, bool>> seenByMaterial;
  uint64_t dropped = 0;
  auto vertexKey = [&](uint32_t v) {
    const float *p = &in.positions[size_t(std::min(v, in.vertexCount - 1)) * 3];
    return (uint64_t(int64_t(std::lround(p[0] * 2000)) & 0x1FFFFF) << 42) |
           (uint64_t(int64_t(std::lround(p[1] * 2000)) & 0x1FFFFF) << 21) |
           uint64_t(int64_t(std::lround(p[2] * 2000)) & 0x1FFFFF);
  };
  for (size_t index = 0; index < in.primitives.size(); ++index) {
    const Primitive &p = in.primitives[index];
    const uint64_t end = std::min<uint64_t>(uint64_t(p.start) + p.count, in.indices.size());
    auto &list = trianglesByMaterial[keyOf(index)];
    auto &seen = seenByMaterial[keyOf(index)];
    for (uint64_t i = p.start; i + 2 < end; i += 3) {
      if (dedup) {
        uint64_t k[3] = {vertexKey(in.indices[i]), vertexKey(in.indices[i + 1]), vertexKey(in.indices[i + 2])};
        std::sort(k, k + 3);
        const uint64_t key = k[0] * 0x9E3779B97F4A7C15ull ^ (k[1] + 0x632BE59BD9B4E019ull) * 31 ^ k[2];
        if (!seen.try_emplace(key, true).second) {
          ++dropped;
          continue;
        }
      }
      list.insert(list.end(), {in.indices[i], in.indices[i + 1], in.indices[i + 2]});
    }
  }
  if (dropped)
    log("vehicles: vehicle %d: %llu duplicate triangles dropped", id, static_cast<unsigned long long>(dropped));
  for (auto &[key, list] : trianglesByMaterial) {
    if (list.empty())
      continue;
    Surface s;
    s.primitive = key.second;
    s.material = s.primitive >= 0 ? in.primitives[s.primitive].material : uint32_t(key.first);
    s.shown = shownMaterial(in, s);
    std::unordered_map<uint32_t, uint32_t> local;
    s.indices.reserve(list.size());
    for (uint32_t v : list) {
      if (v >= in.vertexCount)
        v = 0;
      auto [it, added] = local.try_emplace(v, uint32_t(s.remap.size()));
      if (added)
        s.remap.push_back(v);
      s.indices.push_back(it->second);
    }
    s.positions.resize(s.remap.size() * 3);
    for (size_t k = 0; k < s.remap.size(); ++k)
      std::memcpy(&s.positions[k * 3], &in.positions[size_t(s.remap[k]) * 3], 3 * sizeof(float));
    s.lastPositions = s.positions;
    resolveSurfaceNormals(in, s);
    live.surfaces.push_back(std::move(s));
  }
  if (live.surfaces.empty())
    return false;
  for (size_t i = 0; i < live.surfaces.size(); ++i)
    if (!createSurfaceMesh(api, id, live, in, i)) {
      destroy(api, live);
      return false;
    }
  ++g_rebuilds;
  if (live.builtWith) {
    // Coincident triangles across surfaces (same centroid to 1 mm): what z-fights.
    std::unordered_map<uint64_t, uint32_t> owner;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> overlaps;
    std::vector<uint32_t> selfDuplicates(live.surfaces.size(), 0);
    for (size_t i = 0; i < live.surfaces.size(); ++i) {
      const auto &s = live.surfaces[i];
      const auto &idx = s.indices;
      for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        float c[3] = {};
        for (int k = 0; k < 3; ++k)
          for (int a = 0; a < 3; ++a)
            c[a] += in.positions[size_t(s.remap[idx[t + k]]) * 3 + a] / 3;
        const uint64_t key = (uint64_t(int64_t(std::lround(c[0] * 1000)) & 0x1FFFFF) << 42) |
                             (uint64_t(int64_t(std::lround(c[1] * 1000)) & 0x1FFFFF) << 21) |
                             uint64_t(int64_t(std::lround(c[2] * 1000)) & 0x1FFFFF);
        auto [it, added] = owner.try_emplace(key, uint32_t(i));
        if (!added) {
          if (it->second == i)
            ++selfDuplicates[i];
          else
            ++overlaps[{it->second, uint32_t(i)}];
        }
      }
    }
    for (const auto &[pair, count] : overlaps)
      if (count >= 20)
        log("vehicles:   overlap: surfaces %u (%s) and %u (%s): %u coincident triangles", pair.first,
            in.materialNames.size() > live.surfaces[pair.first].material ? in.materialNames[live.surfaces[pair.first].material].c_str() : "?",
            pair.second,
            in.materialNames.size() > live.surfaces[pair.second].material ? in.materialNames[live.surfaces[pair.second].material].c_str() : "?",
            count);
    for (size_t i = 0; i < selfDuplicates.size(); ++i)
      if (selfDuplicates[i] >= 20)
        log("vehicles:   surface %zu has %u duplicated triangles within itself", i, selfDuplicates[i]);
    for (size_t i = 0; i < live.surfaces.size(); ++i) {
      const uint32_t mid = live.surfaces[i].material;
      const bool resolved = mid < in.job->byMaterialId.size() && in.job->byMaterialId[mid];
      log("vehicles:   surface %zu: material %u %s%s, %zu triangles", i, mid,
          mid < in.materialNames.size() ? in.materialNames[mid].c_str() : "?", resolved ? "" : " (unresolved)",
          live.surfaces[i].indices.size() / 3);
    }
  }
  log("vehicles: vehicle %d (%s): %u vertices, %u indices, %zu primitives, %zu materials -> %zu surfaces", id,
      in.model.c_str(), in.vertexCount, in.indexCount, in.primitives.size(), in.materialNames.size(),
      live.surfaces.size());
  return true;
}

void updateVertices(remixapi_Interface &api, Live &live, const Incoming &in) {
  static const auto updateMesh = nativeFunction<PFN_remixapi_UpdateMeshVerticesEXT>("remixapi_UpdateMeshVerticesEXT");
  if (!updateMesh)
    return;
  static const float epsSq = [] {
    char v[32];
    const float e = GetEnvironmentVariableA("BEAMPT_VEHICLE_EPSILON", v, sizeof(v)) ? std::strtof(v, nullptr) : 1e-4f;
    return e > 0 ? e * e : 0.0f;
  }();
  bool anyUpdated = false;
  for (Surface &s : live.surfaces) {
    if (!s.mesh)
      continue;
    bool dirty = false;
    for (size_t k = 0; k < s.remap.size(); ++k) {
      const float *src = &in.positions[size_t(s.remap[k]) * 3];
      const float *prev = &s.lastPositions[k * 3];
      const float dx = src[0] - prev[0], dy = src[1] - prev[1], dz = src[2] - prev[2];
      if (dx * dx + dy * dy + dz * dz > epsSq) {
        dirty = true;
        break;
      }
    }
    if (!dirty)
      continue;
    for (size_t k = 0; k < s.remap.size(); ++k) {
      const float *src = &in.positions[size_t(s.remap[k]) * 3];
      std::memcpy(&s.positions[k * 3], src, 3 * sizeof(float));
      std::memcpy(&s.lastPositions[k * 3], src, 3 * sizeof(float));
    }
    resolveSurfaceNormals(in, s);
    const remixapi_MeshVerticesEXT u = {0, uint32_t(s.remap.size()), s.positions.data(), s.normals.data(), nullptr};
    if (updateMesh(s.mesh, 1, &u) == REMIXAPI_ERROR_CODE_SUCCESS)
      anyUpdated = true;
    else if (++g_updateFailures <= 5)
      log("vehicles: UpdateMeshVerticesEXT failed");
  }
  if (anyUpdated)
    ++g_updates;
}

} // namespace

void setInstallDir(const std::string &dir) { g_installDir = dir; }

void onNames(int id, const std::string &model, std::vector<std::string> names, const Paints &paints) {
  std::lock_guard<std::mutex> g(g_lock);
  Incoming &in = g_incoming[id];
  const bool changed = !in.job || in.model != model || in.materialNames != names ||
                       std::memcmp(in.paints.data(), paints.data(), sizeof(paints)) != 0;
  in.model = model;
  in.materialNames = std::move(names);
  in.paints = paints;
  if (changed) {
    in.job = std::make_shared<Job>();
    std::thread(prepare, in.job, id, in.model, in.materialNames, paints).detach();
  }
}

void onPrimitives(int id, bool first, const std::vector<Primitive> &primitives) {
  std::lock_guard<std::mutex> g(g_lock);
  Incoming &in = g_incoming[id];
  if (first)
    in.primitives.clear();
  in.primitives.insert(in.primitives.end(), primitives.begin(), primitives.end());
  ++in.topology;
  static int logged = 0;
  if (logged++ < 10)
    log("vehicles: vehicle %d: %zu primitives received (%s chunk)", id, primitives.size(), first ? "first" : "next");
}

void onMaterials(int id, const std::vector<std::pair<uint32_t, uint32_t>> &materials) {
  std::lock_guard<std::mutex> g(g_lock);
  Incoming &in = g_incoming[id];
  bool changed = false;
  for (const auto &[primitive, material] : materials)
    if (primitive < in.primitives.size() && in.primitives[primitive].material != material) {
      in.primitives[primitive].material = material;
      changed = true;
    }
  if (changed)
    ++in.materials;
}

void prepareCookies(std::shared_ptr<CookieJob> job, std::vector<std::string> paths) {
  auto fs = fileSystem();
  auto lib = library("");
  assets::Preparer preparer(
      *fs, *lib,
      [&](assets::TextureData &&t) {
        std::lock_guard<std::mutex> g(job->lock);
        job->queue.emplace_back(std::move(t));
      },
      [](assets::MaterialData &&) {}, "vehicles");
  for (const std::string &ref : paths) {
    const std::string path = materials::findTexture(*fs, "/", ref);
    const uint64_t hash = path.empty() ? 0 : preparer.texture(path, true);
    if (!hash)
      log("vehicles: light cookie %s not found", ref.c_str());
    std::lock_guard<std::mutex> g(job->lock);
    job->hashes[ref] = hash;
  }
}

void onLightDefs(int id, std::vector<LightDef> lights) {
  {
    std::vector<std::string> wanted;
    std::lock_guard<std::mutex> g(g_cookieLock);
    for (const LightDef &l : lights)
      if (l.spot && !l.cookie.empty() && g_cookiesAsked.insert(l.cookie).second)
        wanted.push_back(l.cookie);
    if (!wanted.empty()) {
      auto job = std::make_shared<CookieJob>();
      g_cookieJobs.push_back(job);
      std::thread(prepareCookies, job, std::move(wanted)).detach();
    }
  }
  std::lock_guard<std::mutex> g(g_lock);
  Incoming &in = g_incoming[id];
  in.lightDefs = std::move(lights);
  in.lit.clear();
  log("vehicles: vehicle %d: %zu light props", id, in.lightDefs.size());
}

void onLitLights(int id, std::vector<LitLight> lights) {
  std::lock_guard<std::mutex> g(g_lock);
  auto it = g_incoming.find(id);
  if (it != g_incoming.end())
    it->second.lit = std::move(lights);
}

void onGeometry(int id, uint32_t seq, uint32_t vertexCount, uint32_t indexCount, uint64_t positions, uint64_t normals,
                uint64_t texcoords, uint64_t indices, const float position[3], const float forward[3],
                const float up[3]) {
  static int logged = 0;
  if (logged++ < 5)
    log("vehicles: vehicle %d geometry %u: %u vertices, %u indices, at %.1f %.1f %.1f", id, seq, vertexCount, indexCount,
        position[0], position[1], position[2]);
  if (vertexCount == 0 || indexCount == 0 || vertexCount > 20000000 || indexCount > 60000000)
    return;
  std::lock_guard<std::mutex> g(g_lock);
  Incoming &in = g_incoming[id];
  const bool newTopology = in.vertexCount != vertexCount || in.indexCount != indexCount || in.indices.empty();
  in.positions.resize(size_t(vertexCount) * 3);
  in.normals.resize(size_t(vertexCount) * 3);
  bool ok = copyFrom(positions, in.positions.data(), in.positions.size() * sizeof(float));
  in.hasNormals = normals && copyFrom(normals, in.normals.data(), in.normals.size() * sizeof(float));
  if (ok && newTopology) {
    in.indices.resize(indexCount);
    in.texcoords.resize(size_t(vertexCount) * 2);
    ok = copyFrom(indices, in.indices.data(), in.indices.size() * sizeof(uint32_t));
    if (!copyFrom(texcoords, in.texcoords.data(), in.texcoords.size() * sizeof(float)))
      in.texcoords.clear();
    in.vertexCount = vertexCount;
    in.indexCount = indexCount;
    ++in.topology;
  }
  if (!ok) {
    if (++g_copyFaults <= 5)
      log("vehicles: vehicle %d: reading the Lua arrays faulted", id);
    in.indices.clear();
    in.vertexCount = 0;
    return;
  }
  std::memcpy(in.position, position, sizeof(in.position));
  std::memcpy(in.forward, forward, sizeof(in.forward));
  std::memcpy(in.up, up, sizeof(in.up));
  in.seq = seq;
  ++in.geometry;
}

void onPose(int id, const float position[3], const float forward[3], const float up[3]) {
  std::lock_guard<std::mutex> g(g_lock);
  auto it = g_incoming.find(id);
  if (it == g_incoming.end())
    return;
  std::memcpy(it->second.livePosition, position, sizeof(it->second.livePosition));
  std::memcpy(it->second.liveForward, forward, sizeof(it->second.liveForward));
  std::memcpy(it->second.liveUp, up, sizeof(it->second.liveUp));
  it->second.hasLive = true;
}

void onRemoved(int id) {
  std::lock_guard<std::mutex> g(g_lock);
  g_incoming.erase(id);
}

void clear() {
  std::lock_guard<std::mutex> g(g_lock);
  g_incoming.clear();
}

void update(remixapi_Interface &api) {
  std::lock_guard<std::mutex> g(g_lock);
  // Vehicles gone from the bridge.
  for (auto it = g_live.begin(); it != g_live.end();) {
    if (!g_incoming.count(it->first)) {
      destroy(api, it->second);
      it = g_live.erase(it);
    } else {
      ++it;
    }
  }
  // Light cookies: textures created, then the paths usable.
  {
    std::lock_guard<std::mutex> cg(g_cookieLock);
    for (auto it = g_cookieJobs.begin(); it != g_cookieJobs.end();) {
      CookieJob &job = **it;
      std::lock_guard<std::mutex> jg(job.lock);
      while (!job.queue.empty()) {
        g_cache.createTexture(api, job.queue.front());
        job.queue.pop_front();
      }
      for (auto &[path, hash] : job.hashes)
        g_cookies[path] = hash;
      job.hashes.clear();
      // (A job is done once every path it was asked has an answer.)
      ++it;
    }
  }
  // Prepared vehicle textures and materials, a few milliseconds a frame.
  const auto start = std::chrono::steady_clock::now();
  for (auto &[id, in] : g_incoming) {
    if (!in.job)
      continue;
    for (;;) {
      std::variant<assets::TextureData, assets::MaterialData> item;
      {
        std::lock_guard<std::mutex> jg(in.job->lock);
        if (in.job->queue.empty())
          break;
        item = std::move(in.job->queue.front());
        in.job->queue.pop_front();
      }
      if (auto *t = std::get_if<assets::TextureData>(&item))
        g_cache.createTexture(api, *t);
      else if (auto *m = std::get_if<assets::MaterialData>(&item))
        g_cache.createMaterial(api, m->hash, m);
      if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > 4)
        break;
    }
  }
  for (auto &[id, in] : g_incoming) {
    if (in.vertexCount == 0 || in.primitives.empty() || in.geometry == 0)
      continue;
    Live &live = g_live[id];
    bool materialsReady = false;
    if (in.job && in.job->done && live.builtWith != in.job.get()) {
      std::lock_guard<std::mutex> jg(in.job->lock);
      materialsReady = in.job->queue.empty();
    }
    if (live.topology != in.topology || live.surfaces.empty() || materialsReady) {
      if (!build(api, id, live, in)) {
        live.topology = in.topology; // do not retry every frame
        continue;
      }
      live.topology = in.topology;
      live.geometry = in.geometry;
      if (!live.decided) {
        // World positions, or relative to the vehicle's position?
        double c[3] = {};
        for (uint32_t v = 0; v < in.vertexCount; ++v)
          for (int k = 0; k < 3; ++k)
            c[k] += in.positions[size_t(v) * 3 + k];
        for (double &x : c)
          x /= in.vertexCount;
        const double d = std::sqrt((c[0] - in.position[0]) * (c[0] - in.position[0]) +
                                   (c[1] - in.position[1]) * (c[1] - in.position[1]) +
                                   (c[2] - in.position[2]) * (c[2] - in.position[2]));
        live.worldSpace = d < 25;
        live.decided = true;
        log("vehicles: vehicle %d centroid (%.1f %.1f %.1f), position (%.1f %.1f %.1f): %s", id, c[0], c[1], c[2],
            in.position[0], in.position[1], in.position[2],
            live.worldSpace ? "world-space vertices" : "vertices relative to the vehicle");
      }
      live.materials = in.materials;
    } else if (live.geometry != in.geometry) {
      updateVertices(api, live, in);
      live.geometry = in.geometry;
    }
    if (live.materials != in.materials) {
      // Lights switched: the surfaces whose material changed get a new mesh.
      live.materials = in.materials;
      size_t switchedSurfaces = 0;
      for (size_t i = 0; i < live.surfaces.size(); ++i) {
        Surface &s = live.surfaces[i];
        const uint32_t shown = shownMaterial(in, s);
        if (shown == s.shown)
          continue;
        s.shown = shown;
        static int logged = 0;
        if (logged++ < 40)
          log("vehicles: vehicle %d: surface %zu now %s", id, i,
              shown < in.materialNames.size() ? in.materialNames[shown].c_str() : "?");
        createSurfaceMesh(api, id, live, in, i);
        ++switchedSurfaces;
      }
      g_switches += switchedSurfaces;
    }
    drawLights(api, id, live, in);
    if (live.shownGeometry != live.geometry) {
      // The pose that goes with the shape now shown.
      live.shownGeometry = live.geometry;
      std::memcpy(live.position, in.position, sizeof(live.position));
      std::memcpy(live.forward, in.forward, sizeof(live.forward));
      std::memcpy(live.up, in.up, sizeof(live.up));
    }
    live.hasLive = in.hasLive;
    std::memcpy(live.livePosition, in.livePosition, sizeof(live.livePosition));
    std::memcpy(live.liveForward, in.liveForward, sizeof(live.liveForward));
    std::memcpy(live.liveUp, in.liveUp, sizeof(live.liveUp));
  }
  for (auto &[id, live] : g_live) {
    if (live.surfaces.empty())
      continue;
    remixapi_Transform xform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    static const bool rotate = envFlag("BEAMPT_VEHICLE_ROTATE", false);
    if (!live.worldSpace && !rotate) {
      // The GPU mesh is Y up (BeamNG's glTF exporter writes it unconverted):
      // BeamNG (x, y, z) = (x, -z, y), relative to the vehicle position when
      // it was read. It is placed at the vehicle's live pose: the rotation
      // since the readback (live * read^T) and the live position, so the
      // shape (updated a few times a second, a few frames late) follows the
      // vehicle every frame.
      static const float yUp[3][3] = {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}};
      float rot[3][3];
      const float *pos = live.position;
      if (live.hasLive) {
        float read[3][3], now[3][3], delta[3][3];
        basis(live.forward, live.up, read);
        basis(live.liveForward, live.liveUp, now);
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 3; ++c)
            delta[r][c] = now[r][0] * read[c][0] + now[r][1] * read[c][1] + now[r][2] * read[c][2];
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 3; ++c)
            rot[r][c] = delta[r][0] * yUp[0][c] + delta[r][1] * yUp[1][c] + delta[r][2] * yUp[2][c];
        pos = live.livePosition;
      } else {
        std::memcpy(rot, yUp, sizeof(rot));
      }
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c)
          xform.matrix[r][c] = rot[r][c];
        xform.matrix[r][3] = pos[r];
      }
    } else if (!live.worldSpace) {
      // Experiment: the vehicle's frame (BeamNG vehicles face -Y, Z up; X = Y x Z).
      const float y[3] = {-live.forward[0], -live.forward[1], -live.forward[2]};
      const float *z = live.up;
      const float x[3] = {y[1] * z[2] - y[2] * z[1], y[2] * z[0] - y[0] * z[2], y[0] * z[1] - y[1] * z[0]};
      for (int r = 0; r < 3; ++r) {
        xform.matrix[r][0] = x[r];
        xform.matrix[r][1] = y[r];
        xform.matrix[r][2] = z[r];
        xform.matrix[r][3] = live.position[r];
      }
    }
    static const auto add = nativeFunction<PFN_remixapi_AddSceneInstancesEXT>("remixapi_AddSceneInstancesEXT");
    static const auto change = nativeFunction<PFN_remixapi_ChangeSceneInstancesEXT>("remixapi_ChangeSceneInstancesEXT");
    if (!add || !change) {
      for (const Surface &s : live.surfaces) {
        if (!s.mesh)
          continue;
        remixapi_InstanceInfo inst = {};
        inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
        inst.mesh = s.mesh;
        inst.transform = xform;
        inst.doubleSided = true;
        api.DrawInstance(&inst);
      }
      continue;
    }
    const bool xformChanged =
        !live.hasLastTransform || std::memcmp(&xform, &live.lastTransform, sizeof(xform)) != 0;
    live.scratchAddInfos.clear();
    live.scratchChanges.clear();
    std::vector<size_t> addIndices;
    for (size_t i = 0; i < live.surfaces.size(); ++i) {
      const Surface &s = live.surfaces[i];
      if (!s.mesh)
        continue;
      if (!s.instance) {
        remixapi_InstanceInfo inst = {};
        inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
        inst.mesh = s.mesh;
        inst.transform = xform;
        inst.doubleSided = true;
        live.scratchAddInfos.push_back(inst);
        addIndices.push_back(i);
      } else if (xformChanged) {
        remixapi_SceneInstanceChangeEXT c = {};
        c.instance = s.instance;
        c.fields = REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT;
        c.transform = xform;
        live.scratchChanges.push_back(c);
      }
    }
    if (!live.scratchAddInfos.empty()) {
      live.scratchAddHandles.assign(live.scratchAddInfos.size(), 0);
      if (add(live.scratchAddInfos.data(), uint32_t(live.scratchAddInfos.size()), live.scratchAddHandles.data()) ==
          REMIXAPI_ERROR_CODE_SUCCESS) {
        for (size_t j = 0; j < addIndices.size(); ++j)
          live.surfaces[addIndices[j]].instance = live.scratchAddHandles[j];
      }
    }
    if (!live.scratchChanges.empty())
      change(live.scratchChanges.data(), uint32_t(live.scratchChanges.size()));
    live.lastTransform = xform;
    live.hasLastTransform = true;
  }
}

void releaseAll(remixapi_Interface &api) {
  std::lock_guard<std::mutex> g(g_lock);
  for (auto &[id, live] : g_live)
    destroy(api, live);
  g_live.clear();
  if (g_paint)
    api.DestroyMaterial(g_paint);
  g_paint = nullptr;
  g_cache.destroyAll(api);
}

std::string status() {
  std::lock_guard<std::mutex> g(g_lock);
  size_t lights = 0;
  for (const auto &[id, live] : g_live)
    lights += live.lights.size();
  char line[240];
  std::snprintf(line, sizeof(line),
                "vehicles: %zu live, %llu rebuilds, %llu vertex updates, %llu copy faults, %llu material switches, %zu lights",
                g_live.size(), static_cast<unsigned long long>(g_rebuilds), static_cast<unsigned long long>(g_updates),
                static_cast<unsigned long long>(g_copyFaults), static_cast<unsigned long long>(g_switches), lights);
  return line;
}

} // namespace beampt::vehicles
