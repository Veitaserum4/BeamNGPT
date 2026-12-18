#pragma once

// The Lua bridge's channel. BeamNG sandboxes LuaJIT's FFI (no ffi.load, no
// function declarations), so the GE extension sends text datagrams to
// 127.0.0.1:<BEAMPT_PORT, default 47811> with its LuaSocket:
//   V x y z fx fy fz ux uy uz fovYDeg   the main camera: position, forward, up (every frame)
//   C x y z qx qy qz qw fovYDeg   the same as a quaternion (x, y, z, w)
//   L /levels/<name>/            a level started
//   U                            the level ended
// Vehicles (see vehicles.h):
//   N id model|paints|material...          material names, by material id; paints:
//                                          the three jbeam paints, each r g b (sRGB)
//                                          metallic roughness clearcoat clearcoatRoughness;
//                                          a material may end @first,second: the mesh's
//                                          texture coordinates per metre where it uses it
//                                          (both sets), for detail normal maps
//   P id first (start count material switches)...   primitives (switches: 1 for a
//                                          glow mesh's, whose material changes)
//   G id seq ...                           a mesh readback (array addresses)
//   T id x y z fx fy fz ux uy uz           the live pose (every frame)
//   M id (primitive material)...           switching primitives' materials, on change
//   J id count (pid spot r g b brightness range inner outer radius cookie)...   light props
//                                          (cookie: a texture path, '-' for none)
//   O id count (pid x y z dx dy dz ux uy uz brightness)...   lit lights (each frame, while any)
//   X id                                   the vehicle is gone
namespace beampt::bridge {
// Starts the receiver thread once (any thread).
void start();
} // namespace beampt::bridge
