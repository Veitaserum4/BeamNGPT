#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "level/mesh.h"
#include "level/vfs.h"

// TSStatic shapes: COLLADA (.dae) geometry at each of its detail levels, in
// the shape's own space (Z up, metres). CPU only.
namespace beampt::shape {

// A lower detail level: drawn where the shape's size on screen (pixels)
// falls below the level above's size (Torque's detail sizes, the trailing
// numbers of its mesh names).
struct Level {
  int size = 0;
  std::vector<mesh::Surface> surfaces;
  uint32_t triangles = 0;
};

struct Shape {
  std::vector<mesh::Surface> surfaces; // its highest detail: one per (object, material)
  mesh::Bounds bounds;                 // of the highest detail
  uint32_t triangles = 0;
  int detailSize = 0;        // the highest detail's size (INT32_MAX: unnumbered)
  std::vector<Level> lower;  // the lower details, largest size first
  // Diagnostics: meshes dropped as collision/lower LOD/billboards.
  uint32_t droppedCollision = 0, droppedLod = 0;
};

// Parses COLLADA text. False (error set) on XML or structure errors.
bool parseDae(const std::string &text, Shape &out, std::string *error = nullptr);

// Loads a TSStatic shape by its shapeName: a .dae directly, or a .cdae's
// sibling .dae (the compiled body is not read yet). False when neither exists.
bool load(const vfs::FileSystem &fs, const std::string &path, Shape &out, std::string *error = nullptr);

// The trailing detail size of a Torque mesh name ("wall300" -> 300,
// "Colmesh-1" -> -1); `object` gets the name without it. False when the name
// has no trailing number.
bool detailSize(const std::string &name, std::string &object, int &size);

} // namespace beampt::shape
