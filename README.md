# BeamPT

[![Build](https://github.com/Veitaserum4/BeamNGPT/actions/workflows/build.yml/badge.svg)](https://github.com/Veitaserum4/BeamNGPT/actions/workflows/build.yml)

BeamNG.drive rendered by [OpenRemix](https://github.com/OpenRenderCollective/OpenRemix).


What is drawn:

- **Levels:**
  - terrain, with BeamNG's material layers blended and their macro/detail maps;
  - static shapes (TSStatic), switching detail levels as the game does;
  - water planes, blocks and rivers, with waves, shore foam and wet ground;
  - the NUMOS sky, following the game's time of day and weather.
- **Vehicles:**
  - their deformed meshes;
  - their materials as BeamNG composites them: every material layer, the three paints
    spread by the colour palette map (colour, metallic, roughness), and the clear coat
    as an OpenPBR coat;
  - detail normal maps such as the paint's orange peel, tiled in object space at the density
    BeamNG gives them;
  - glass as thin, transmissive panes, opaque where the game's glass is opaque;
  - their lights: glowing lamps (the game's own material switches) and the headlight, brake,
    reverse and indicator light sources, with BeamNG's beam patterns (light cookies).
- **The UI:** the game's CEF UI, composited over the path-traced frame.

## Requirements

- BeamNG.drive 0.40 or later, run with `-gfx vk`, in windowed or borderless mode.
- An OpenRemix runtime with:
  - OpenPBR materials (`remixapi_MaterialOpenPbrEXT`, upstream `main`). Without them, cars
    have no clear coat (`BEAMPT_OPENPBR=0` leaves it out).
  - `remixapi_MaterialDetailNormalEXT` for the orange peel (OpenRemix branch `detail-normal`
    until it is merged). Older runtimes ignore it.
  - The colour/blend modulation API: upstream `main` once
    [#119](https://github.com/OpenRenderCollective/OpenRemix/pull/119) is merged, until then that
    PR's branch merged into `main`. Without it, terrain layers do not blend.
- An RTX GPU with enough VRAM for the game and the path tracer in one process (12 GB works).

## Build, deploy, run

```
scripts\build.cmd                         # meson + VS clang-cl into _work\build
_work\build\level_tests.exe "<BeamNG dir>"  # parser tests against the installed levels
_work\build\beampt_dump.exe "<BeamNG dir>" gridmap_v2 _work\reports\gridmap_v2.obj
powershell scripts\deploy.ps1             # layer + OpenRemix runtime -> _work\dist, Lua mod -> user folder
powershell scripts\launch.ps1 -level gridmap_v2
```

`build.cmd` expects OpenRemix at `%USERPROFILE%\Desktop\UnityRTX\OpenRemix`. Pass
`-Dopenremix_include=<openremix>/public/include` (and `-Dvulkan_include=`, `-Dsdl_include=` if needed)
as extra arguments on its first run to use another checkout.

`deploy.ps1 -Runtime` packages the current OpenRemix build (`scripts/package_runtime.py`, which runs
OpenRemix's own packager) into `_work/dist/openremix`. `-RuntimeDir` uses another runtime folder and
`-RemixDll` drops a newer `remix.dll` into it. The log is written to `_work/dist/beampt.log`.

### Continuous builds

`.github/workflows/build.yml` builds the layer and the tools on every push and pull request. It uses
windows-2022, VS clang-cl, OpenRemix `main`'s public headers and Vulkan-Headers. The `BeamPT-<commit>`
artifact holds the layer and its manifest, `openremix-defaults`, the Lua mod and the tools. It does
not include an OpenRemix runtime. A pushed `v*` tag also publishes that package as a release zip.
The level tests need an installed game, so CI only builds them.

### Default OpenRemix settings

`config/openremix` (a `Default` profile and the `state.conf` that selects it) ships as
`openremix-defaults` next to the layer. At start, if the game folder's `openremix` settings folder (or
`REMIX_CONFIG_DIR`) has neither a `state.conf` nor a `profiles` folder, the host copies the defaults
there. Settings that already exist are left alone. To update the defaults, copy
`<BeamNG dir>/openremix/profiles/Default.conf` over `config/openremix/profiles/Default.conf`. Turn
`rtx.native.gpuPassTimers` back off first if a measurement left it on.

## Environment switches

| Variable | Effect |
| --- | --- |
| `BEAMPT_GAME_DRAWS=1` | Keep the game's own draws. |
| `BEAMPT_DROP_DISPATCHES=1` | Also drop the game's compute dispatches. This leaves vehicles undeformed. |
| `BEAMPT_UI=0`, `BEAMPT_TRACE_UI=1` | No UI capture; log the UI's image traffic. |
| `BEAMPT_PORT` | The bridge's UDP port. The default is 47811. |
| `BEAMPT_LOAD_BUDGET_MS` | Per-frame time spent creating Remix resources. The default is 6. |
| `BEAMPT_GPU_TIMERS=1` | Turn on OpenRemix's per-pass GPU timers at start. |
| `BEAMPT_NORMAL_GL=1` | Read normal maps as OpenGL (green up) rather than DirectX. |
| `BEAMPT_LOD=0`, `BEAMPT_LOD_SCALE` | Shapes switch detail levels by on-screen size, the way the game does (its `_L500`/`_L300`/`_L80` meshes), and baked cells of small shapes switch in distance bands. `BEAMPT_LOD=0` always draws the highest detail. `BEAMPT_LOD_SCALE` scales the pixel size the switch is based on (default 1; above 1 keeps higher detail further out). |
| `BEAMPT_BAKE_TRIANGLES` | Shapes with up to this many triangles are baked into 128 m cells (default 1000; 0: none). |
| `BEAMPT_TERRAIN_BLEND=0` | One material per terrain triangle, with no layer sheets. |
| `BEAMPT_TERRAIN_ERROR` | Terrain simplification tolerance in metres (default 0.02; 0: every sample). |
| `BEAMPT_TERRAIN_AO`, `BEAMPT_TERRAIN_FOOTPRINT` | Terrain detail-map ambient occlusion strength, and the footprint used to fade detail with distance. |
| `BEAMPT_WATER=0`, `BEAMPT_WATER_WAVES=0` | No water; flat water. |
| `BEAMPT_WAVE_GRID` | The wave mesh's resolution (default 160). |
| `BEAMPT_RIPPLE_SCALE`, `BEAMPT_WATER_COLOR_SCALE` | Scale the ripple normals; scale the water's colour. |
| `BEAMPT_UNDERWATER=0` | Do not send the water medium for the camera underwater. |
| `BEAMPT_SHORE=0` | No shore foam and no wet-ground darkening. |
| `BEAMPT_FOAM_SCALE`, `BEAMPT_FOAM_LIFT` | Scale the foam's opacity (default 1). Set the foam's height above the still water (default 0.02 m). |
| `BEAMPT_WET_SCALE`, `BEAMPT_WET_BAND`, `BEAMPT_WET_MAX_DEPTH` | Scale the wet darkening (default 1). Set how far up the shore the ground is wet (default 0.15 m plus the waves' height). Set how deep the darkened ground goes before it fades out (default 8 m, or the water's fog depth if that is shallower). |
| `BEAMPT_SKY=0` | No NUMOS sky: the level's sun light instead. |
| `BEAMPT_LIGHT_SCALE` | Scales vehicle lights (default 1). Their brightness comes from the jbeam (candela / 5000), in the units the sun uses. |
| `BEAMPT_LIGHT_COOKIES=0` | Vehicle spot lights without their beam patterns: plain cones. |
| `BEAMPT_OPENPBR=0` | No OpenPBR: no clear coat, and glass is plain translucent glass. |
| `BEAMPT_DETAIL_NORMALS=0`, `BEAMPT_DETAIL_SCALE` | No detail normal maps (the paint's orange peel); scale their strength (default 1). |
| `BEAMPT_VEHICLE_GLASS=0` | Vehicle glass as the game's alpha-blended sheets rather than transmissive panes. |
| `BEAMPT_VEHICLE_BAKE_SIZE` | The largest side of a vehicle material's composited maps (default 2048). |
| `BEAMPT_VEHICLE_DEDUP=0` | Keep coincident duplicate vehicle triangles. Some parts are layered twice and z-fight when path traced. |
| `BEAMPT_VEHICLE_EPSILON` | Vertex movement (metres) below which a vehicle surface is not updated (default 0.0001). |
| `BEAMPT_ENGINE_NORMALS=1` | Use the engine's vehicle normals instead of recomputing them. |
| `BEAMPT_TEST_LEVEL` + `BEAMPT_GAME_DIR` | Load a level in any Vulkan app (smoke test with `vkcube`). |

## Not yet

- The level reader does not cover:
  - DecalRoad and MeshRoad splines;
  - forest items and ground cover;
  - decals;
  - level lights;
  - the `.cdae` body format (only the sibling `.dae` is read).
- Vehicle props, the separate non-flexbody meshes such as gauges' needles, are not drawn.

## Dev aid: Lua requests

When `<BeamNG user folder>/current/beampt.request` exists, the mod runs it as GE Lua, about once a
second, then deletes it. This is for scripted tests, for example:

```lua
core_environment.setTimeOfDay({time = 0.5}) -- night
be:getPlayerVehicle(0):queueLuaCommand('electrics.setLightsState(1)') -- low beams
```

Write the file under another name and rename it into place, so the mod never reads it half written.
`<BeamNG dir>/openremix/screenshot.request` (an empty file) makes OpenRemix save `screenshot.png`
there.
