#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "level/mesh.h"
#include "level/vfs.h"

// TSStatic shapes: COLLADA (.dae) geometry at its highest detail level, in
// the shape's own space (Z up, metres). CPU only.
namespace beampt::shape {

struct Shape {
  std::vector<mesh::Surface> surfaces; // one per (object, material)
  mesh::Bounds bounds;
  uint32_t triangles = 0;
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
