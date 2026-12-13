#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "level/json.h"
#include "level/vfs.h"

// A level's scene objects, read from its items.level.json tree (the
// counterpart of SourcePT's BSP entity lump). CPU only.
namespace beampt::scene {

// Row-major 3x4, column vectors: p' = M * [p, 1] (Torque's MatrixF::mulP and
// remixapi_Transform agree).
struct Transform {
  float m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
  static Transform compose(const Transform &parent, const Transform &child);
  void apply(const float in[3], float out[3]) const;
  void applyDir(const float in[3], float out[3]) const;
};

struct StaticShape {
  std::string shape; // virtual path of the .dae / .cdae
  Transform transform;
  std::string name;
};

struct Terrain {
  std::string file; // .ter
  float position[3] = {};
  float squareSize = 1;
  float maxHeight = 2048;
  std::vector<std::string> materials; // from the .terrain.json when present
};

struct GroundPlane {
  std::string material;
  float z = 0;
  float squareSize = 128;
  float scaleU = 1, scaleV = 1;
};

struct Sun {
  bool present = false;
  float azimuth = 0, elevation = 45; // degrees
  float color[3] = {1, 1, 1};
  float brightness = 1;
};

struct Fog {
  float color[3] = {0.8f, 0.85f, 0.9f};
  float density = 0;
  float visibleDistance = 2000;
};

struct Spawn {
  std::string name;
  float position[3] = {};
};

struct Level {
  std::string dir;  // "/levels/<name>/"
  std::string name; // "<name>"
  std::vector<StaticShape> statics;
  std::vector<Terrain> terrains;
  std::vector<GroundPlane> groundPlanes;
  std::vector<Spawn> spawns;
  Sun sun;
  Fog fog;
  // Diagnostics: objects by class (all of them, handled or not), and the
  // prefabs that could not be read.
  std::vector<std::pair<std::string, uint32_t>> classCounts;
  std::vector<std::string> missingPrefabs;
  uint32_t skippedHidden = 0;
};

// The transform an object's fields describe: position (array or "x y z"),
// rotationMatrix (9 floats, row-major) or rotation ("ax ay az degrees"), and
// scale.
Transform objectTransform(const json::Value &object);

// Reads a level by its directory ("/levels/smallgrid/" or "smallgrid").
// False when it has no main/items.level.json (error set).
bool loadLevel(const vfs::FileSystem &fs, const std::string &levelDir, Level &out, std::string *error = nullptr);

// Parses a legacy TorqueScript object file (.prefab, older .mis) into objects
// shaped like items.level.json lines ("class", "name", fields as strings,
// "__children" for nested objects).
bool parseTorqueScript(const std::string &text, std::vector<json::Value> &out);

} // namespace beampt::scene
