// Level reader tests against the installed game's smallgrid and gridmap_v2.
//   level_tests <BeamNG install dir>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "level/json.h"
#include "level/materials.h"
#include "level/scene.h"
#include "level/shape.h"
#include "level/shore.h"
#include "level/terrain.h"
#include "level/vfs.h"

using namespace beampt;

static int g_failures = 0;
#define CHECK(cond)                                                                                                    \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                      \
      ++g_failures;                                                                                                    \
    }                                                                                                                  \
  } while (0)

// The simplified terrain (terrain::build with maxError): every edge inside
// the terrain is shared by exactly two triangles across all chunks (no cracks
// or T-junctions), every sample lies near the surface (within 2 maxError), and it
// has far fewer triangles than the full grid.
// Blended layers: the same opaque triangles; every sheet triangle lies on an
// opaque one of a lower layer, and its layer's coverage is above zero at one
// of the samples it spans.
static void terrainBlendTests(const terrain::HeightField &field, const scene::Terrain &t) {
  const auto plain = terrain::build(field, t, 64, 1, 0.02f);
  const auto blended = terrain::build(field, t, 64, 1, 0.02f, true);
  CHECK(plain.size() == blended.size());
  auto layerOf = [&](const std::string &name) {
    for (size_t i = 0; i < field.materials.size(); ++i)
      if (field.materials[i] == name)
        return int(i);
    return -1;
  };
  auto keyOf = [&](const mesh::Surface &s, size_t i) {
    uint64_t k[3];
    for (int c = 0; c < 3; ++c) {
      const auto &v = s.vertices[s.indices[i + c]];
      k[c] = uint64_t(std::lround((v.position[1] - t.position[1]) / t.squareSize)) << 32 |
             uint64_t(std::lround((v.position[0] - t.position[0]) / t.squareSize));
    }
    std::sort(k, k + 3);
    return k[0] * 0x9E3779B97F4A7C15ull ^ k[1] * 0xC2B2AE3D27D4EB4Full ^ k[2];
  };
  size_t opaqueTriangles = 0, plainTriangles = 0, sheetTriangles = 0, orphans = 0, notAbove = 0, uncovered = 0;
  for (size_t c = 0; c < blended.size(); ++c) {
    for (const auto &s : plain[c].surfaces)
      plainTriangles += s.indices.size() / 3;
    std::unordered_map<uint64_t, int> opaque;
    for (const auto &s : blended[c].surfaces)
      for (size_t i = 0; i + 2 < s.indices.size(); i += 3, ++opaqueTriangles)
        opaque[keyOf(s, i)] = layerOf(s.material);
    int previous = -1;
    for (const auto &s : blended[c].overlays) {
      const int layer = layerOf(s.material);
      CHECK(layer > previous); // ascending
      previous = layer;
      for (size_t i = 0; i + 2 < s.indices.size(); i += 3, ++sheetTriangles) {
        const auto found = opaque.find(keyOf(s, i));
        if (found == opaque.end()) {
          ++orphans;
          continue;
        }
        notAbove += found->second >= layer;
        uint32_t x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
        for (int k = 0; k < 3; ++k) {
          const auto &v = s.vertices[s.indices[i + k]];
          const uint32_t x = std::min(uint32_t(std::lround((v.position[0] - t.position[0]) / t.squareSize)), field.size - 1);
          const uint32_t y = std::min(uint32_t(std::lround((v.position[1] - t.position[1]) / t.squareSize)), field.size - 1);
          x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
        }
        bool any = false;
        for (uint32_t y = y0; y <= y1 && !any && (x1 - x0 + 1) * (y1 - y0 + 1) <= 1024; ++y)
          for (uint32_t x = x0; x <= x1 && !any; ++x)
            any = terrain::layerCoverage(field, x, y, uint8_t(layer));
        uncovered += !any && (x1 - x0 + 1) * (y1 - y0 + 1) <= 1024;
      }
    }
  }
  std::printf("terrain blended: %zu opaque triangles (unblended %zu), %zu in sheets: %zu orphans, %zu not above their "
              "opaque layer, %zu uncovered\n",
              opaqueTriangles, plainTriangles, sheetTriangles, orphans, notAbove, uncovered);
  CHECK(opaqueTriangles == plainTriangles);
  CHECK(orphans == 0 && notAbove == 0 && uncovered == 0);
}

static void terrainSimplificationTests(const terrain::HeightField &field, const scene::Terrain &t) {
  const float maxError = 0.02f;
  const auto chunks = terrain::build(field, t, 64, 1, maxError);
  CHECK(chunks.size() == 32 * 32);
  const uint32_t n = field.size; // cells a side of the simplified grid
  const float scale = t.maxHeight / 65535.0f;
  auto gridOf = [&](const mesh::Vertex &v, uint32_t &x, uint32_t &y) {
    x = uint32_t(std::lround((v.position[0] - t.position[0]) / t.squareSize));
    y = uint32_t(std::lround((v.position[1] - t.position[1]) / t.squareSize));
  };
  auto sample = [&](uint32_t x, uint32_t y) {
    x = std::min(x, field.size - 1), y = std::min(y, field.size - 1);
    return float(field.heights[size_t(y) * field.size + x]) * scale;
  };
  std::unordered_map<uint64_t, int> edges;
  size_t triangles = 0, checkedSamples = 0, wrongWinding = 0;
  float worst = 0;
  for (size_t c = 0; c < chunks.size(); ++c)
   for (const auto &s : chunks[c].surfaces) {
    for (size_t i = 0; i + 2 < s.indices.size(); i += 3, ++triangles) {
      uint32_t x[3], y[3];
      for (int k = 0; k < 3; ++k)
        gridOf(s.vertices[s.indices[i + k]], x[k], y[k]);
      const int64_t cross = (int64_t(x[1]) - x[0]) * (int64_t(y[2]) - y[0]) - (int64_t(y[1]) - y[0]) * (int64_t(x[2]) - x[0]);
      wrongWinding += cross <= 0;
      for (int k = 0; k < 3; ++k) {
        uint64_t a = uint64_t(y[k]) * (n + 1) + x[k], b = uint64_t(y[(k + 1) % 3]) * (n + 1) + x[(k + 1) % 3];
        if (a > b)
          std::swap(a, b);
        ++edges[a << 32 | b];
      }
      // The error bound, on every 37th chunk (all samples in the triangle).
      if (c % 37 || cross == 0)
        continue;
      const uint32_t lowX = std::min({x[0], x[1], x[2]}), highX = std::max({x[0], x[1], x[2]});
      const uint32_t lowY = std::min({y[0], y[1], y[2]}), highY = std::max({y[0], y[1], y[2]});
      for (uint32_t py = lowY; py <= highY; ++py)
        for (uint32_t px = lowX; px <= highX; ++px) {
          const double w0 = double((int64_t(x[1]) - px) * (int64_t(y[2]) - py) - (int64_t(y[1]) - py) * (int64_t(x[2]) - px)) / cross;
          const double w1 = double((int64_t(x[2]) - px) * (int64_t(y[0]) - py) - (int64_t(y[2]) - py) * (int64_t(x[0]) - px)) / cross;
          const double w2 = 1 - w0 - w1;
          if (w0 < -1e-9 || w1 < -1e-9 || w2 < -1e-9)
            continue;
          const double surface = w0 * sample(x[0], y[0]) + w1 * sample(x[1], y[1]) + w2 * sample(x[2], y[2]);
          worst = std::max(worst, float(std::abs(surface - sample(px, py))));
          ++checkedSamples;
        }
    }
  }
  size_t open = 0, overShared = 0;
  for (const auto &[key, count] : edges) {
    const uint64_t a = key >> 32, b = key & 0xffffffffu;
    const uint64_t ax = a % (n + 1), ay = a / (n + 1), bx = b % (n + 1), by = b / (n + 1);
    const bool border = (ax == bx && (ax == 0 || ax == n)) || (ay == by && (ay == 0 || ay == n));
    if (count > 2)
      ++overShared;
    else if (count == 1 && !border)
      ++open;
  }
  std::printf("terrain simplified to %.3f m: %zu triangles (full grid %llu), worst sampled error %.4f m over %zu "
              "samples, %zu open edges\n",
              maxError, triangles, static_cast<unsigned long long>(2ull * n * n), worst, checkedSamples, open);
  CHECK(open == 0);
  CHECK(overShared == 0);
  CHECK(wrongWinding == 0);
  CHECK(worst <= 2 * maxError); // measured at split points only: interior samples may exceed maxError a little
  CHECK(checkedSamples > 0);
  CHECK(triangles < 2ull * n * n / 4);
}

static void jsonTests() {
  json::Value v;
  CHECK(json::parse("{\"a\": [1, 2, 3,], // comment\n \"b\": \"x\", /* c */ }", v));
  CHECK(v["a"].size() == 3 && v["a"][2].asNumber() == 3);
  CHECK(v["b"].asString() == "x");
  CHECK(v["missing"].isNull());
  std::vector<json::Value> stream;
  CHECK(json::parseStream("{\"x\":1}\n{\"x\":2}\n", stream) && stream.size() == 2);
  CHECK(json::Value{}.asBool(true));
  json::Value s;
  CHECK(json::parse("\"0\"", s) && !s.asBool(true));
}

static void scriptTests() {
  std::vector<json::Value> out;
  const char *text = "//--- OBJECT WRITE BEGIN ---\r\n$ThisPrefab = new SimGroup() {\r\n   canSave = \"1\";\r\n"
                     "   new TSStatic() {\r\n      shapeName = \"levels/x/a.dae\";\r\n      position = \"1 2 3\";\r\n"
                     "      rotation = \"0 0 1 90\";\r\n   };\r\n};\r\n";
  CHECK(scene::parseTorqueScript(text, out));
  CHECK(out.size() == 1 && out[0]["class"].asString() == "SimGroup");
  CHECK(out[0]["__children"].size() == 1);
  const json::Value &t = out[0]["__children"][0];
  CHECK(t["shapeName"].asString() == "levels/x/a.dae");
  const scene::Transform xf = scene::objectTransform(t);
  const float x[3] = {1, 0, 0};
  float r[3];
  xf.apply(x, r);
  // +X rotated 90 degrees about +Z lands on +Y, then offset by the position.
  CHECK(std::abs(r[0] - 1) < 1e-4f && std::abs(r[1] - 3) < 1e-4f && std::abs(r[2] - 3) < 1e-4f);
}

static void installTests(const char *install) {
  vfs::FileSystem fs;
  CHECK(fs.mountInstall(install));
  CHECK(fs.fileCount() > 1000);
  CHECK(vfs::FileSystem::key("\\Levels\\SmallGrid\\..\\smallgrid/./info.json") == "/levels/smallgrid/info.json");
  // .link redirect: smallgrid's asphalt texture points into /assets.
  std::vector<uint8_t> bytes;
  CHECK(fs.read("/levels/smallgrid/art/shapes/misc/asphalt_01_a_d.dds", bytes) && bytes.size() > 128);
  CHECK(bytes.size() > 4 && std::memcmp(bytes.data(), "DDS ", 4) == 0);

  scene::Level small;
  std::string error;
  CHECK(scene::loadLevel(fs, "smallgrid", small, &error));
  CHECK(small.name == "smallgrid");
  CHECK(!small.spawns.empty());
  CHECK(small.sun.present);

  scene::Level grid;
  CHECK(scene::loadLevel(fs, "/levels/gridmap_v2/", grid, &error));
  CHECK(grid.terrains.size() == 1);
  CHECK(!grid.statics.empty());
  {
    // Water: gridmap_v2's blocks and rivers, their ripple maps found.
    size_t blocks = 0, rivers = 0;
    for (const auto &w : grid.waters) {
      blocks += w.kind == scene::Water::Kind::Block;
      if (w.kind == scene::Water::Kind::River) {
        ++rivers;
        CHECK(w.nodes.size() >= 2);
      }
      CHECK(w.fogDensity > 0);
      CHECK(fs.exists(w.rippleTex));
    }
    CHECK(blocks > 0 && rivers > 0);
    std::printf("water: %zu bodies (%zu blocks, %zu rivers)\n", grid.waters.size(), blocks, rivers);
  }
  if (!grid.terrains.empty()) {
    terrain::HeightField field;
    CHECK(fs.read(grid.terrains[0].file, bytes));
    CHECK(terrain::parse(bytes, field, &error));
    CHECK(field.size == 2048);
    CHECK(field.materials.size() == 8);
    const auto chunks = terrain::build(field, grid.terrains[0], 64, 16);
    CHECK(chunks.size() == 4); // 127 cells at step 16 -> 2x2 chunks of 64
    terrainSimplificationTests(field, grid.terrains[0]);
    terrainBlendTests(field, grid.terrains[0]);
  }
  {
    std::vector<uint8_t> ter;
    terrain::HeightField field;
    CHECK(fs.read("/levels/smallgrid/smallgrid.ter", ter) && terrain::parse(ter, field, &error));
    CHECK(field.size == 256 && field.version == 7);
  }

  shape::Shape barrier;
  CHECK(shape::load(fs, "/levels/smallgrid/art/shapes/misc/gm_alpha_barrier.cdae", barrier, &error));
  CHECK(barrier.triangles > 0);
  CHECK(barrier.droppedCollision > 0); // its Colmesh
  std::string object;
  int size = 0;
  CHECK(shape::detailSize("ind_bld_c300", object, size) && object == "ind_bld_c" && size == 300);
  CHECK(shape::detailSize("Colmesh-1", object, size) && size == -1);
  {
    // Detail levels: gridmap_v2's curved block has L500, L300 and L80; the
    // highest is the shape itself, the others lower levels, largest first,
    // each with fewer triangles (its edge decals drop out).
    shape::Shape curved;
    CHECK(shape::load(fs, "/levels/gridmap_v2/art/shapes/grid/s_gm_block_curved_32m.cdae", curved, &error));
    CHECK(curved.detailSize == 500);
    CHECK(curved.droppedCollision > 0); // its Colmesh, in an unnamed child node
    CHECK(curved.lower.size() == 2);
    if (curved.lower.size() == 2) {
      CHECK(curved.lower[0].size == 300 && curved.lower[1].size == 80);
      CHECK(curved.lower[0].triangles > 0 && curved.lower[0].triangles < curved.triangles);
      CHECK(curved.lower[1].triangles > 0 && curved.lower[1].triangles <= curved.lower[0].triangles);
    }
  }

  materials::Library lib;
  lib.load(fs, {"/levels/smallgrid/"});
  const materials::Material *grid10 = lib.find("grid_10_diff");
  CHECK(grid10 && grid10->baseColor == "/assets/materials/baked_props/grid_10/grid_10_diff.dds");
  if (grid10) {
    std::vector<uint8_t> tex;
    materials::Image img;
    CHECK(fs.read(grid10->baseColor, tex) && materials::decode(tex, grid10->baseColor, true, img, &error));
    CHECK(img.width > 0 && img.mips > 0 && !img.data.empty());
  }
}


// shore::slice: a sloping triangle under a flat surface cut at depth levels:
// the pieces cover the part between the outer levels (their area adds up),
// each lies between two neighbouring levels, and the windings agree.
static void shoreTests() {
  const float tri[3][3] = {{0, 0, 1}, {10, 0, -4}, {0, 10, 1}}; // under z = 0: depths -1, 4, -1
  const shore::Surface flat = [](float, float, float &z) {
    z = 0;
    return true;
  };
  auto area = [](const shore::Vertex &a, const shore::Vertex &b, const shore::Vertex &c) {
    const float ux = b.position[0] - a.position[0], uy = b.position[1] - a.position[1];
    const float vx = c.position[0] - a.position[0], vy = c.position[1] - a.position[1];
    return 0.5f * (ux * vy - uy * vx);
  };
  std::vector<shore::Vertex> out;
  shore::slice(tri, nullptr, flat, {-2, 0, 1, 2, 5}, out); // depths -1 .. 4 at the corners
  CHECK(!out.empty() && out.size() % 3 == 0);
  float total = 0;
  bool between = true, wound = true;
  for (size_t i = 0; i + 2 < out.size(); i += 3) {
    const float a = area(out[i], out[i + 1], out[i + 2]);
    total += a;
    wound = wound && a >= -1e-4f;
    float lo = 1e30f, hi = -1e30f;
    for (int k = 0; k < 3; ++k) {
      lo = std::min(lo, out[i + k].depth);
      hi = std::max(hi, out[i + k].depth);
    }
    bool inOne = false;
    const float levels[] = {-2, 0, 1, 2, 5};
    for (int k = 0; k < 4; ++k)
      inOne = inOne || (lo >= levels[k] - 1e-4f && hi <= levels[k + 1] + 1e-4f);
    between = between && inOne;
  }
  CHECK(std::fabs(total - 50) < 1e-2f);
  CHECK(between);
  CHECK(wound);
  out.clear();
  shore::slice(tri, nullptr, flat, {0, 2}, out); // depths 0 .. 2 only: part of it
  total = 0;
  for (size_t i = 0; i + 2 < out.size(); i += 3)
    total += area(out[i], out[i + 1], out[i + 2]);
  CHECK(total > 1 && total < 50);
  out.clear();
  const shore::Surface none = [](float, float, float &) { return false; };
  shore::slice(tri, nullptr, none, {-2, 5}, out);
  CHECK(out.empty());
  CHECK(shore::foamAmount(0, 2) == 0 && shore::foamAmount(2, 2) == 0);
  CHECK(std::fabs(shore::foamAmount(std::sqrt(0.2f) * 2, 2) - 0.8f) < 1e-3f);
  CHECK(std::fabs(shore::wetAmount(0.5f, 0.5f, 0.3f, 0, 8) - 0.3f) < 1e-5f);
  CHECK(shore::wetAmount(-0.3f, 0.5f, 0.3f, 0.2f, 8) == 0 && shore::wetAmount(8, 0.5f, 0.3f, 0.2f, 8) == 0);
}

int main(int argc, char **argv) {
  shoreTests();
  jsonTests();
  scriptTests();
  if (argc > 1)
    installTests(argv[1]);
  else
    std::printf("no install dir: skipping install tests\n");
  std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "passed", g_failures);
  return g_failures ? 1 : 0;
}
