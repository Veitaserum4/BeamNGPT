# BeamPT

BeamNG.drive rendered by [OpenRemix](https://github.com/OpenRenderCollective/OpenRemix), in the
manner of SourcePT. Phase 1: the game runs on its Vulkan renderer (`-gfx vk`) with the game's own
rendering switched off, and the current level is read from its files and path traced.

## How it works

- **`src/layer`**: `VK_LAYER_BEAMPT_openremix`, an explicit Vulkan layer.
  - It moves each game surface onto its own hidden window, so the game window's swapchain belongs
    to OpenRemix.
  - It drops every draw and dispatch the game records, unless `BEAMPT_GAME_DRAWS=1` is set.
  - It runs an OpenRemix frame after each game present.
  - OpenRemix's own Vulkan instance ("Remix Shell") passes through untouched.
- **`src/level`**: the level reader. It is CPU only, the counterpart of SourcePT's `bsp_world`. It
  covers:
  - the zip/loose virtual file system, including `.link` redirects;
  - `items.level.json` trees, with prefabs in both `.prefab.json` and TorqueScript form;
  - `.ter` terrain heightmaps (versions 7 to 9);
  - COLLADA shapes at their highest detail;
  - `*.materials.json`, with DDS (BC1 to BC7) and PNG/JPG textures.
- **`src/host`**: the OpenRemix side.
  - It starts the runtime on the game window, and restarts it if that window is destroyed.
  - `level_world` reads the level on a worker thread. The render thread then creates textures,
    materials, meshes and scene instances within a per-frame budget.
- **`src/layer/ui_capture`**: the game UI. CEF paints into linear-tiled BGRA images that the CPU writes,
  and BeamNG copies the dirty rectangles into its UI image. The layer reads those rectangles from the
  mapped source images and the host composites the result with OpenRemix's UI draw list (premultiplied
  alpha). `BEAMPT_UI=0` turns this off and `BEAMPT_TRACE_UI=1` logs image traffic.
- **`mod/beampt`**: the GE Lua bridge. BeamNG sandboxes LuaJIT's FFI, so the bridge sends UDP
  datagrams to `127.0.0.1:47811`: the camera every frame, plus level start and end. The protocol is
  in `src/host/bridge_udp.h`.

## Build, deploy, run

```
scripts\build.cmd                         # meson + VS clang-cl into _work\build
_work\build\level_tests.exe "<BeamNG dir>"  # parser tests against the installed levels
_work\build\beampt_dump.exe "<BeamNG dir>" gridmap_v2 _work\reports\gridmap_v2.obj
powershell scripts\deploy.ps1             # layer + OpenRemix runtime -> _work\dist, Lua mod -> user folder
powershell scripts\launch.ps1 -level gridmap_v2
```

`deploy.ps1 -Runtime` packages the current OpenRemix build (`scripts/package_runtime.py`, which runs
OpenRemix's own packager) into `_work/dist/openremix`. `-RuntimeDir` uses another runtime folder and
`-RemixDll` drops a newer `remix.dll` into it. The log is written to
`_work/dist/beampt.log`.

Default OpenRemix settings: `config/openremix` (a `Default` profile and the `state.conf` that selects
it) ships as `openremix-defaults` next to the layer. At start, if the game folder's `openremix`
settings folder (or `REMIX_CONFIG_DIR`) has neither a `state.conf` nor a `profiles` folder, the host
copies the defaults there. Settings that already exist are left alone.

Environment switches:

| Variable | Effect |
| --- | --- |
| `BEAMPT_GAME_DRAWS=1` | Keep the game's own draws. |
| `BEAMPT_NORMAL_GL=1` | Read normal maps as OpenGL (green up) rather than DirectX. |
| `BEAMPT_LOAD_BUDGET_MS` | Per-frame time spent creating Remix resources. The default is 6. |
| `BEAMPT_PORT` | The bridge's UDP port. The default is 47811. |
| `BEAMPT_SHORE=0` | No shore foam and no wet-ground darkening. |
| `BEAMPT_FOAM_SCALE`, `BEAMPT_FOAM_LIFT` | Scale the foam's opacity (default 1). Set the foam's height above the still water (default 0.02 m). |
| `BEAMPT_WET_SCALE`, `BEAMPT_WET_BAND`, `BEAMPT_WET_MAX_DEPTH` | Scale the wet darkening (default 1). Set how far up the shore the ground is wet (default 0.15 m plus the waves' height). Set how deep the darkened ground goes before it fades out (default 8 m, or the water's fog depth if that is shallower). |
| `BEAMPT_LOD`, `BEAMPT_LOD_SCALE` | Shapes switch detail levels by on-screen size, the way the game does (its `_L500`/`_L300`/`_L80` meshes). Baked cells of small shapes switch in distance bands. `BEAMPT_LOD=0` always draws the highest detail. `BEAMPT_LOD_SCALE` scales the pixel size the switch is based on (default 1; above 1 keeps higher detail further out). |
| `BEAMPT_LIGHT_SCALE` | Scales vehicle lights: headlights, brake lights and the other light props (default 1). Their brightness comes from the jbeam (candela / 5000), in the units the sun uses. |
| `BEAMPT_TEST_LEVEL` + `BEAMPT_GAME_DIR` | Load a level in any Vulkan app (smoke test with `vkcube`). |

Play in windowed or borderless mode.

## Not yet

- Vehicles are not drawn while the game's draws are dropped.
- The level reader does not cover:
  - DecalRoad and MeshRoad splines;
  - forest items;
  - decals;
  - water;
  - level lights;
  - terrain layer blending (one material per terrain chunk for now);
  - the `.cdae` body format (only the sibling `.dae` is read).

## Dev aid: Lua requests

When `<BeamNG user folder>/current/beampt.request` exists, the mod runs it as GE Lua, about once a second, then deletes it. This is for scripted tests, for example:

```lua
core_environment.setTimeOfDay({time = 0.5}) -- night
be:getPlayerVehicle(0):queueLuaCommand('electrics.setLightsState(1)') -- low beams
```

Write the file under another name and rename it into place, so the mod never reads it half written.
