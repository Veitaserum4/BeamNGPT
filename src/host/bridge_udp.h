#pragma once

// The Lua bridge's channel. BeamNG sandboxes LuaJIT's FFI (no ffi.load, no
// function declarations), so the GE extension sends text datagrams to
// 127.0.0.1:<BEAMPT_PORT, default 47811> with its LuaSocket:
//   V x y z fx fy fz ux uy uz fovYDeg   the main camera: position, forward, up (every frame)
//   C x y z qx qy qz qw fovYDeg   the same as a quaternion (x, y, z, w)
//   L /levels/<name>/            a level started
//   U                            the level ended
namespace beampt::bridge {
// Starts the receiver thread once (any thread).
void start();
} // namespace beampt::bridge
