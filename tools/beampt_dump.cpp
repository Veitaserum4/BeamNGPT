#include <algorithm>
// Offline check of the level reader: parses a level from a BeamNG install and
// writes its world (terrain + static shapes) as OBJ for a look in Blender.
//   beampt_dump <install dir> <level> [out.obj] [--no-terrain] [--max-shapes N] [--terrain-error M]
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "level/materials.h"
#include "level/scene.h"
#include "level/shape.h"
#include "level/terrain.h"
#include "level/vfs.h"

using namespace beampt;

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: beampt_dump <install dir> <level> [out.obj] [--no-terrain] [--max-shapes N] [--terrain-error M]\n");
    return 2;
  }
  const auto t0 = std::chrono::steady_clock::now();
  auto ms = [&] {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  };
  bool terrainOn = true;
  size_t maxShapes = SIZE_MAX;
  float terrainError = 0;
  const char *outPath = nullptr;
  for (int i = 3; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--no-terrain"))
      terrainOn = false;
    else if (!std::strcmp(argv[i], "--max-shapes") && i + 1 < argc)
      maxShapes = size_t(std::atoll(argv[++i]));
    else if (!std::strcmp(argv[i], "--terrain-error") && i + 1 < argc)
      terrainError = float(std::atof(argv[++i]));
    else
      outPath = argv[i];
  }
  vfs::FileSystem fs;
  if (!fs.mountInstall(argv[1])) {
    std::fprintf(stderr, "not a BeamNG install: %s\n", argv[1]);
    return 1;
  }
  std::printf("vfs: %zu archives, %zu files (%.0f ms)\n", fs.archiveCount(), fs.fileCount(), ms());
  scene::Level level;
  std::string error;
  if (!scene::loadLevel(fs, argv[2], level, &error)) {
    std::fprintf(stderr, "level: %s\n", error.c_str());
    return 1;
  }
  if (!error.empty())
    std::printf("level warnings:\n%s", error.c_str());
  std::printf("level %s: %zu statics, %zu terrains, %zu ground planes, %zu spawns, %u hidden (%.0f ms)\n",
              level.name.c_str(), level.statics.size(), level.terrains.size(), level.groundPlanes.size(),
              level.spawns.size(), level.skippedHidden, ms());
  for (const auto &kv : level.classCounts)
    std::printf("  %-28s %u\n", kv.first.c_str(), kv.second);
  for (const auto &p : level.missingPrefabs)
    std::printf("  missing prefab %s\n", p.c_str());
  materials::Library lib;
  lib.load(fs, {"/art/", "/assets/", "/core/", level.dir});
  std::printf("materials: %zu from %zu files, %zu errors (%.0f ms)\n", lib.size(), lib.fileCount(), lib.errors.size(),
              ms());
  for (size_t i = 0; i < lib.errors.size() && i < 5; ++i)
    std::printf("  %s\n", lib.errors[i].c_str());

  FILE *obj = outPath ? std::fopen(outPath, "wb") : nullptr;
  uint64_t vertexBase = 1, triangles = 0;
  std::map<std::string, int> unknownMaterials;
  auto writeSurface = [&](const mesh::Surface &s, const scene::Transform *xf) {
    triangles += s.indices.size() / 3;
    if (!lib.find(s.material) && !lib.findTerrain(s.material))
      ++unknownMaterials[s.material];
    if (!obj)
      return;
    std::fprintf(obj, "usemtl %s\n", s.material.empty() ? "none" : s.material.c_str());
    for (const auto &v : s.vertices) {
      float p[3];
      if (xf)
        xf->apply(v.position, p);
      else
        std::memcpy(p, v.position, sizeof(p));
      // OBJ viewers are Y up: (x, z, -y).
      std::fprintf(obj, "v %.3f %.3f %.3f\n", p[0], p[2], -p[1]);
    }
    for (size_t i = 0; i + 2 < s.indices.size(); i += 3)
      std::fprintf(obj, "f %llu %llu %llu\n", (unsigned long long)(vertexBase + s.indices[i]),
                   (unsigned long long)(vertexBase + s.indices[i + 1]),
                   (unsigned long long)(vertexBase + s.indices[i + 2]));
    vertexBase += s.vertices.size();
  };
  if (terrainOn) {
    for (const auto &t : level.terrains) {
      std::vector<uint8_t> bytes;
      terrain::HeightField field;
      if (!fs.read(t.file, bytes) || !terrain::parse(bytes, field, &error)) {
        std::printf("terrain %s: %s\n", t.file.c_str(), error.c_str());
        continue;
      }
      // OBJ output without a simplification: every 4th sample.
      const auto chunks = terrain::build(field, t, 64, obj && terrainError <= 0 ? 4 : 1, terrainError);
      size_t triangles = 0;
      for (const auto &c : chunks)
        for (const auto &surface : c.surfaces)
          triangles += surface.indices.size() / 3;
      std::printf("terrain %s: v%u size %u, %zu materials, %zu chunks, %zu triangles (error %.3f m)\n", t.file.c_str(),
                  field.version, field.size, field.materials.size(), chunks.size(), triangles, terrainError);
      for (const auto &c : chunks)
        for (const auto &surface : c.surfaces)
          writeSurface(surface, nullptr);
    }
  }
  std::map<std::string, std::unique_ptr<shape::Shape>> shapes;
  size_t failed = 0, drawn = 0;
  for (const auto &s : level.statics) {
    if (drawn >= maxShapes)
      break;
    auto &cached = shapes[s.shape];
    if (!cached) {
      cached = std::make_unique<shape::Shape>();
      if (!shape::load(fs, s.shape, *cached, &error)) {
        if (++failed <= 10)
          std::printf("shape %s: %s\n", s.shape.c_str(), error.c_str());
        continue;
      }
    }
    if (cached->surfaces.empty())
      continue;
    ++drawn;
    for (const auto &surf : cached->surfaces)
      writeSurface(surf, &s.transform);
  }
  std::printf("shapes: %zu unique, %zu failed, %zu instances, %llu triangles total (%.0f ms)\n", shapes.size(), failed,
              drawn, (unsigned long long)triangles, ms());
  if (std::getenv("BEAMPT_DUMP_SHAPE_STATS")) {
    // Shapes by draws (instances x surfaces): what a renderer drawing each
    // instance's surfaces separately records.
    std::map<std::string, size_t> uses;
    for (const auto &s : level.statics)
      ++uses[s.shape];
    std::vector<std::pair<size_t, std::string>> byDraws;
    for (const auto &[name, count] : uses)
      if (const auto &shape = shapes[name])
        byDraws.push_back({count * shape->surfaces.size(), name});
    std::sort(byDraws.rbegin(), byDraws.rend());
    for (size_t i = 0; i < byDraws.size() && i < 25; ++i) {
      const auto &shape = *shapes[byDraws[i].second];
      std::printf("  %6zu draws: %5zu x %2zu surfaces, %6llu triangles  %s\n", byDraws[i].first,
                  uses[byDraws[i].second], shape.surfaces.size(), (unsigned long long)shape.triangles,
                  byDraws[i].second.c_str());
    }
  }
  std::printf("unknown materials: %zu\n", unknownMaterials.size());
  int shown = 0;
  for (const auto &kv : unknownMaterials)
    if (shown++ < 15)
      std::printf("  %s (%d)\n", kv.first.c_str(), kv.second);
  if (obj)
    std::fclose(obj);
  return 0;
}
