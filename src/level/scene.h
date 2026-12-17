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

// A body of water (WaterPlane: an ocean to the horizon at its height;
// WaterBlock: a box whose top is the surface; River: a spline of nodes).
struct Water {
  enum class Kind { Plane, Block, River } kind = Kind::Plane;
  std::string name;
  Transform transform; // Block: position, rotation and scale (x, y size, z depth)
  // River nodes: x y z (world), width, depth, normal x y z.
  std::vector<std::array<float, 8>> nodes;
  float subdivideLength = 3;
  float baseColor[3] = {0.1f, 0.3f, 0.4f};      // 0..1, sRGB
  float underwaterColor[3] = {0.1f, 0.3f, 0.4f}; // 0..1, sRGB
  bool hasUnderwaterColor = false;
  float fogDensity = 0.1f, fogDensityOffset = 0; // per metre, metres
  float depthGradientMax = 50;
  std::string depthGradientTex;
  std::string rippleTex;
  // Its three ripple layers: texture scale (metres a repeat), direction,
  // speed (repeats a second) and magnitude.
  struct Ripple {
    float scale[2] = {1, 1}, direction[2] = {0, 1}, speed = 0, magnitude = 1;
  } ripples[3];
  float rippleMagnitude = 1;
  // Its three waves (BeamNG's vertex undulation): height += magnitude x
  // sin(speed x t + direction . xy), each magnitude times overallWaveMagnitude;
  // full within 15 m of the camera, none beyond undulateMaxDist.
  struct Wave {
    float direction[2] = {0, 1}, speed = 1, magnitude = 0.2f;
  } waves[3];
  float waveMagnitude = 1;
  float undulateMaxDist = 50;
  float specularPower = 48;
  // Shore foam (waterP.hlsl): foamTex, every foamScale metres (its most
  // opaque layer's), in water up to foamMaxDepth deep, times
  // overallFoamOpacity.
  std::string foamTex;
  std::string foamTexLevel; // the level's own copy (art/water/<name>): core/ is not shipped
  float foamScale = 1;
  float foamMaxDepth = 2, foamOpacity = 1;
  // What is under the surface darkens with its depth: by wetDarkening at
  // wetDepth and below (underwaterFog.h.hlsl).
  float wetDepth = 1.5f, wetDarkening = 0.2f;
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
  std::vector<Water> waters;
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
