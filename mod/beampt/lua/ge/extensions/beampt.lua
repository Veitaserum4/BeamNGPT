-- BeamPT bridge: hands the camera and the loaded level to the BeamPT Vulkan
-- layer (VkLayer_beampt.dll, in the process when the game runs with -gfx vk
-- and the layer enabled), which renders the level with OpenRemix.
-- BeamNG sandboxes LuaJIT's FFI, so this talks to the layer with UDP datagrams
-- on 127.0.0.1 (see src/host/bridge_udp.h for the protocol).
local M = {}

local logTag = 'beampt'
local port = 47811
local udp
local format = string.format
local vehicles = {} -- id -> state

local function connect()
  if udp then return true end
  if not socket then
    log('E', logTag, 'LuaSocket is not available')
    return false
  end
  udp = socket.udp()
  udp:settimeout(0)
  local ok, err = udp:setpeername('127.0.0.1', port)
  if not ok then
    log('E', logTag, 'cannot address 127.0.0.1:' .. port .. ': ' .. tostring(err))
    udp = nil
    return false
  end
  log('I', logTag, 'bridge to the BeamPT layer on 127.0.0.1:' .. port)
  return true
end

-- "/levels/smallgrid/main.level.json" -> "/levels/smallgrid/"
local function levelDir(path)
  if type(path) ~= 'string' then return nil end
  local dir = path:match('^/?(levels/[^/]+/)')
  return dir and ('/' .. dir) or nil
end

local function sendLevel(path)
  local dir = levelDir(path)
  if dir and connect() then udp:send('L ' .. dir) end
end

-- BeamNG's own frame is dropped while the layer renders, but its textures,
-- shadow maps and reflection cubes still sit in VRAM, and with OpenRemix in
-- the same process that oversubscribes the GPU (passes run several times
-- slower once Windows starts evicting). So while the layer is present the
-- game's GPU-heavy settings drop to their lowest, at runtime only: the
-- values the options menu saved are left alone, and are applied again
-- whenever the settings change, so this runs after every apply.
-- The layer owns the bridge port, so a port that cannot be bound means the
-- layer is in the process.
local function layerPresent()
  if not socket then return false end
  local probe = socket.udp()
  if not probe then return false end
  local ok = probe:setsockname('127.0.0.1', port)
  probe:close()
  return not ok
end

local reduced = {
  ['$pref::Video::textureReductionLevel'] = 2,
  ['$pref::Reflect::refractTexScale'] = 0.5,
  ['$pref::Shadows::disable'] = 2,
  ['$pref::Shadows::textureScalar'] = 0.25,
  ['$pref::BeamNGVehicle::dynamicReflection::enabled'] = false,
  ['$pref::BeamNGVehicle::dynamicReflection::textureSize'] = 128,
  ['$pref::BeamNGVehicle::dynamicMirrors::enabled'] = false,
  ['$pref::BeamNGVehicle::dynamicMirrors::textureSize'] = 128,
  ['$pref::Water::disableTrueReflections'] = true,
}

local function reduceGameRendering()
  if not M.reduceGame or not VariableRegistry or not layerPresent() then return end
  local textures = false
  local changed = {}
  for name, value in pairs(reduced) do
    local now = VariableRegistry.get(name)
    if tostring(now) ~= tostring(value) then
      VariableRegistry.set(name, value)
      changed[#changed + 1] = name .. ' ' .. tostring(now) .. ' -> ' .. tostring(value)
      if name == '$pref::Video::textureReductionLevel' then textures = true end
    end
  end
  if #changed == 0 then return end
  log('I', logTag, 'game rendering reduced for the BeamPT layer: ' .. table.concat(changed, ', '))
  if textures and reloadTextures then reloadTextures() end
end

local function onExtensionLoaded()
  connect()
  reduceGameRendering()
  -- Loaded while a level is already running (mod enabled mid-session).
  local mission = getMissionFilename and getMissionFilename() or ''
  if mission ~= '' then sendLevel(mission) end
end

local function onClientPostStartMission(levelPath)
  log('I', logTag, 'level started: ' .. tostring(levelPath))
  reduceGameRendering()
  sendLevel(levelPath)
end

local function onClientEndMission()
  if udp then udp:send('U') end
  for _, st in pairs(vehicles) do
    for _, r in ipairs(st.pending or {}) do r.request:free() end
  end
  vehicles = {}
end

-- Vehicles: the engine's deformed vehicle mesh (GPUMesh.bng_getGPUMesh, as
-- the glTF exporter reads it), one request in flight per vehicle. The layer
-- runs in this process, so the arrays stay here and their addresses go over
-- the bridge; the layer copies them as each message arrives (two vertex
-- buffers alternate, so a copy never races the next readback).
local ffi = require('ffi')

-- Diagnostics into the layer's log (BeamNG buffers its own log file).
local function diag(msg)
  log('I', logTag, msg)
  if udp then udp:send('D ' .. msg) end
end

-- BeamNG's sandboxed ffi.cast returns the array itself; its tostring
-- ("cdata<float [?]>: 0x7ff4...") carries the address, sent as hex.
local function address(p)
  return tostring(p):match('0x(%x+)') or '0'
end

local function allVehicles()
  local list = {}
  if getAllVehicles then
    for _, v in ipairs(getAllVehicles()) do list[#list + 1] = v end
  elseif be then
    for i = 0, be:getObjectCount() - 1 do list[#list + 1] = be:getObject(i) end
  end
  return list
end

local function sendTopology(id, st, mesh, veh)
  -- material names, by material id
  local names = veh.getMaterialNames and veh:getMaterialNames() or {}
  local parts = {}
  for i = 1, #names do parts[i] = tostring(names[i]) end
  -- the paint colour (instanceDiffuse materials): ColorF (r g b) or Point4F (x y z)
  local c = veh.color
  local paint = '1 1 1'
  if c then
    paint = format('%.4f %.4f %.4f', c.r or c.x or 1, c.g or c.y or 1, c.b or c.z or 1)
  end
  udp:send('N ' .. id .. ' ' .. (veh.getPath and veh:getPath() or '') .. '|' .. paint .. '|' .. table.concat(parts, '|'))
  -- primitives of every flexmesh: start, count, material
  local prims = {}
  for f = 0, mesh.flexmeshesCount - 1 do
    local flex = mesh:flexmeshes(f)
    local n = flex.primitivesCount
    if n > 0 then
      local arr = ffi.new('gpuPrimitive_t[?]', n)
      if flex:primitivesGet(arr) then
        for k = 0, n - 1 do
          prims[#prims + 1] = format('%d %d %d', arr[k].startIndex, arr[k].indexCount, arr[k].materialId)
        end
      end
    end
  end
  -- datagrams stay under 60 KB: primitives go in chunks
  local chunk = {}
  local first = true
  local function flush()
    udp:send('P ' .. id .. ' ' .. (first and '1' or '0') .. ' ' .. table.concat(chunk, ' '))
    first = false
    chunk = {}
  end
  for i = 1, #prims do
    chunk[#chunk + 1] = prims[i]
    if #chunk >= 2000 then flush() end
  end
  if #chunk > 0 or first then flush() end
  diag(format('vehicle %d: %d vertices, %d indices, %d flexmeshes, %d props, %d primitives, %d materials',
    id, mesh.verticesCount, mesh.indicesCount, mesh.flexmeshesCount, mesh.propmeshesCount, #prims, #names))
end

local function readMesh(id, st, mesh, veh)
  local nv, ni = mesh.verticesCount, mesh.indicesCount
  if nv == 0 or ni == 0 then return end
  local topology = nv .. ':' .. ni
  if st.topology ~= topology then
    st.topology = topology
    st.vertices = {ffi.new('float[?]', nv * 3), ffi.new('float[?]', nv * 3)}
    st.normals = M.sendNormals and {ffi.new('float[?]', nv * 3), ffi.new('float[?]', nv * 3)} or nil
    st.uv = ffi.new('float[?]', nv * 2)
    st.indices = ffi.new('uint32_t[?]', ni)
    mesh:indicesGet(st.indices)
    if mesh.uv1Count == nv then mesh:uv1Get(st.uv) end
    st.slot = 0
    st.seq = 0
    sendTopology(id, st, mesh, veh)
  end
  st.slot = 1 - st.slot
  local v = st.vertices[st.slot + 1]
  local n = st.normals and st.normals[st.slot + 1] or nil
  local trace = (st.seq or 0) < 2
  if trace then diag(format('vehicle %d: reading %d vertices (slot %d)', id, nv, st.slot)) end
  if not mesh:verticesGet(v) then
    if not st.vertexWarned then
      st.vertexWarned = true
      diag(format('vehicle %d: verticesGet refused (%d vertices)', id, nv))
    end
    return
  end
  local hasNormals = M.sendNormals and n and mesh.normalsCount == nv and mesh:normalsGet(n)
  st.seq = st.seq + 1
  -- the vertices are relative to the vehicle position when the readback was requested
  local p = st.requestPosition or veh:getPosition()
  if trace then diag(format('vehicle %d: read; normals %s; sending geometry %d', id, tostring(hasNormals), st.seq)) end
  local f, u = st.requestForward or veh:getDirectionVector(), st.requestUp or veh:getDirectionVectorUp()
  local line = format('G %d %d %d %d %s %s %s %s %.4f %.4f %.4f %.5f %.5f %.5f %.5f %.5f %.5f', id, st.seq, nv, ni,
    address(v), hasNormals and address(n) or '0', address(st.uv), address(st.indices), p.x, p.y, p.z, f.x, f.y, f.z,
    u.x, u.y, u.z)
  if trace then diag('geometry line: ' .. line) end
  local vel = veh.getVelocity and veh:getVelocity()
  if M.traceOrigin and M.traceOrigin > 0 and vel and vel:length() > 3 then
    M.traceOrigin = M.traceOrigin - 1
    local now = veh:getPosition()
    -- sum of the first vertex block (cheap centroid proxy): every 97th vertex
    local sx, sy, sz, n = 0, 0, 0, 0
    for k = 0, nv - 1, 97 do
      sx, sy, sz, n = sx + v[k * 3], sy + v[k * 3 + 1], sz + v[k * 3 + 2], n + 1
    end
    diag(format('origin seq %d req %.4f %.4f %.4f now %.4f %.4f %.4f c %.4f %.4f %.4f', st.seq, p.x, p.y, p.z,
      now.x, now.y, now.z, sx / n, -sz / n, sy / n))
  end
  M.frameGeometry[#M.frameGeometry + 1] = line
end

-- How often a vehicle's mesh is read back (each a GPU copy of its whole
-- deformed mesh, which the layer then uploads): the player's vehicle and any
-- within nearDistance of the camera every frame; others every
-- distance / farStep frames (at most maxInterval), and no more than
-- farBudget of those per frame. Placement is not affected: every vehicle's
-- pose is sent each frame, only deformation and wheel spin update less often.
M.nearDistance = 25
M.farStep = 25
M.maxInterval = 12
M.farBudget = 2
M.frame = 0

local function updateVehicles(cx, cy, cz)
  if not GPUMesh or not GPUMesh.bng_getGPUMesh then return end
  local seen = {}
  M.frame = M.frame + 1
  local player = be and be.getPlayerVehicleID and be:getPlayerVehicleID(0) or -1
  local farLeft = M.farBudget
  for _, veh in ipairs(allVehicles()) do
    local id = veh:getID()
    seen[id] = true
    local st = vehicles[id]
    if not st then
      st = {}
      vehicles[id] = st
    end
    -- the live pose, every frame: the layer places the latest shape with it
    do
      local p, f, u = veh:getPosition(), veh:getDirectionVector(), veh:getDirectionVectorUp()
      M.framePoses[#M.framePoses + 1] = format('T %d %.4f %.4f %.4f %.5f %.5f %.5f %.5f %.5f %.5f', id, p.x, p.y, p.z,
        f.x, f.y, f.z, u.x, u.y, u.z)
    end
    -- Readbacks pipelined: one started per frame, up to four in flight, each
    -- with the pose it was requested at. Consume at most one ready readback
    -- per frame so bursts of completions don't starve the next frame into
    -- half-rate updates (only drop excess if > 2 are already queued and ready).
    st.pending = st.pending or {}
    local pending = st.pending
    while #pending > 2 and pending[1].request.dataIsReady and pending[2].request.dataIsReady and pending[3].request.dataIsReady do
      table.remove(pending, 1).request:free()
    end
    if #pending > 0 and pending[1].request.dataIsReady then
      local r = table.remove(pending, 1)
      st.requestPosition, st.requestForward, st.requestUp = r.position, r.forward, r.up
      local ok, err = pcall(readMesh, id, st, r.request, veh)
      if not ok and not st.warned then
        st.warned = true
        diag('vehicle ' .. id .. ' mesh error: ' .. tostring(err))
      end
      r.request:free()
    end
    local p = veh:getPosition()
    local dx, dy, dz = p.x - cx, p.y - cy, p.z - cz
    local distance = math.sqrt(dx * dx + dy * dy + dz * dz)
    local near = id == player or distance <= M.nearDistance
    local due = near or (M.frame >= (st.due or 0) and farLeft > 0)
    if #pending < 4 and due then
      if not near then
        farLeft = farLeft - 1
        st.due = M.frame + math.min(M.maxInterval, math.max(2, math.floor(distance / M.farStep)))
      end
      pending[#pending + 1] = {request = GPUMesh.bng_getGPUMesh(id), position = p,
        forward = veh:getDirectionVector(), up = veh:getDirectionVectorUp()}
    end
  end
  for id, st in pairs(vehicles) do
    if not seen[id] then
      for _, r in ipairs(st.pending or {}) do r.request:free() end
      vehicles[id] = nil
      udp:send('X ' .. id)
    end
  end
end

-- The sky: BeamNG's sun and moon (ScatterSky, which core_celestial or the
-- TimeOfDay object positions) and its weather (core_environment), for the
-- NUMOS sky.
local skyId
local function scatterSky()
  if skyId then
    local obj = scenetree.findObjectById(skyId)
    if obj then return obj end
    skyId = nil
  end
  local names = scenetree.findClassObjects('ScatterSky')
  local obj = names and names[1] and scenetree.findObject(names[1])
  if obj then skyId = obj:getID() end
  return obj
end

local monthStart = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334}
local function skyLine()
  local sky = scatterSky()
  if not sky then return nil end
  local sunAz, sunEl = tonumber(sky.azimuth), tonumber(sky.elevation)
  if not sunAz or not sunEl then return nil end
  local moonAz, moonEl = tonumber(sky.moonAzimuth) or 0, tonumber(sky.moonElevation) or -90
  local hours, day = 12, 0
  local tod = core_environment and core_environment.getTimeOfDay and core_environment.getTimeOfDay()
  if tod and tod.time then
    -- time 0 is 12:00 on BeamNG's clock.
    hours = ((tod.time + 0.5) % 1) * 24
    local month, d = tonumber(tod.month), tonumber(tod.day)
    if month and d and month >= 1 and month <= 12 then day = monthStart[month] + d end
  end
  return format('S %.4f %.4f %.4f %.4f %.4f %.5f %d', sunAz, sunEl, moonAz, moonEl,
    tonumber(sky.moonIllumination) or 0.5, hours, day)
end

local function number(fn)
  if not core_environment or not core_environment[fn] then return -1 end
  local ok, v = pcall(core_environment[fn])
  return ok and tonumber(v) or -1
end

local lastWeather = -math.huge
local function sendWeather()
  local now = os.clock()
  if now - lastWeather < 0.5 then return end
  lastWeather = now
  local wx, wy = 0, 0
  if core_environment and core_environment.getCloudWindDirection then
    local ok, dir = pcall(core_environment.getCloudWindDirection)
    if ok and dir then wx, wy = dir.x or 0, dir.y or 0 end
  end
  local drops = number('getPrecipitation')
  udp:send(format('W %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.8f %.2f %.1f', number('getCloudCover'),
    number('getCloudAltitudeKm'), number('getCloudCirrusCoverage'), number('getCloudCirrusAltitudeKm'),
    number('getWindSpeed'), wx, wy, number('getFogDensity'), number('getFogAtmosphereHeight'), math.max(drops, 0)))
end

local function onPreRender()
  if M.reduceAt and os.clock() >= M.reduceAt then
    M.reduceAt = nil
    reduceGameRendering()
  end
  if not udp or not core_camera then return end
  local ok, x, y, z = pcall(core_camera.getPositionXYZ)
  if not ok or not x then return end
  -- BeamNG's own camera axes (its quaternion convention is not assumed).
  local fx, fy, fz = core_camera.getForwardXYZ()
  local up = core_camera.getUp()
  -- BeamNG's fovDeg is vertical.
  M.framePoses = {}
  M.frameGeometry = {}
  local ok2, err = pcall(updateVehicles, x, y, z)
  if not ok2 and not M.vehicleError then
    M.vehicleError = true
    diag('vehicles error: ' .. tostring(err))
  end
  -- One datagram per frame: the camera and every vehicle's pose of the same
  -- frame, applied together by the layer (separate datagrams let a rendered
  -- frame pair one frame's camera with another's vehicle: jitter).
  local camera = format('V %.4f %.4f %.4f %.6f %.6f %.6f %.6f %.6f %.6f %.3f', x, y, z, fx, fy, fz, up.x, up.y, up.z,
    core_camera.getFovDeg() or 60)
  local okSky, sky = pcall(skyLine)
  if okSky and sky then
    camera = camera .. '\n' .. sky
  elseif not okSky and not M.skyError then
    M.skyError = true
    diag('sky error: ' .. tostring(sky))
  end
  udp:send('F\n' .. camera .. (#M.framePoses > 0 and ('\n' .. table.concat(M.framePoses, '\n')) or ''))
  local okWeather, err3 = pcall(sendWeather)
  if not okWeather and not M.weatherError then
    M.weatherError = true
    diag('weather error: ' .. tostring(err3))
  end
  for i = 1, #M.frameGeometry do
    udp:send(M.frameGeometry[i])
  end
end

M.onExtensionLoaded = onExtensionLoaded
M.onClientPostStartMission = onClientPostStartMission
M.onClientEndMission = onClientEndMission
M.onPreRender = onPreRender
-- After the options menu (or anything else) applied the settings.
-- Deferred a second: the settings modules' own apply may run after this hook.
M.onSettingsChanged = function() M.reduceAt = os.clock() + 1 end
-- extensions.beampt.reduceGame = false keeps the game's settings as they are.
M.reduceGame = true
M.traceOrigin = 0
M.sendNormals = false
M.framePoses = {}
M.frameGeometry = {}

return M
