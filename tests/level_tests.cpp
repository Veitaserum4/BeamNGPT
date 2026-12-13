// Level reader tests against the installed game's smallgrid and gridmap_v2.
//   level_tests <BeamNG install dir>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "level/json.h"
#include "level/materials.h"
#include "level/scene.h"
#include "level/shape.h"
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
  if (!grid.terrains.empty()) {
    terrain::HeightField field;
    CHECK(fs.read(grid.terrains[0].file, bytes));
    CHECK(terrain::parse(bytes, field, &error));
    CHECK(field.size == 2048);
    CHECK(field.materials.size() == 8);
    const auto chunks = terrain::build(field, grid.terrains[0], 64, 16);
    CHECK(chunks.size() == 4); // 127 cells at step 16 -> 2x2 chunks of 64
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

int main(int argc, char **argv) {
  jsonTests();
  scriptTests();
  if (argc > 1)
    installTests(argv[1]);
  else
    std::printf("no install dir: skipping install tests\n");
  std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "passed", g_failures);
  return g_failures ? 1 : 0;
}
