-- BeamPT: which of the vehicle's light props are lit, for the BeamPT layer.
-- Loaded into each vehicle's Lua by the GE extension (beampt.lua), which
-- places the lights (the engine's prop transforms) and sends them on. The
-- report goes to GE whenever it changes: each lit SPOTLIGHT/POINTLIGHT prop
-- as "pid:brightness" (0..1 of its jbeam brightness), the way props.lua
-- drives the engine's prop lights. (Glowing lenses need nothing here: the
-- mesh readback carries the switched materials.)
local M = {}

local min, max, floor = math.min, math.max, math.floor
local concat = table.concat
local last
local parts = {}

local function lightStates()
  local props = v.data and v.data.props
  if not props or props[0] == nil then return '' end
  table.clear(parts)
  local evals = electrics.values
  for i = 0, tableSizeC(props) - 1 do
    local p = props[i]
    if p and p.pid and (p.mesh == 'SPOTLIGHT' or p.mesh == 'POINTLIGHT') and not p.hidden and not p.disabled then
      local val = evals[p.func] or 0
      if type(val) == 'boolean' then val = val and 1 or 0 end
      if type(val) == 'number' and val > 0 then
        local scale = 1
        if p.scaleLight then
          local lo, hi = p.scaleLightBrightnessMinInput or 0, p.scaleLightBrightnessMaxInput or 1
          scale = hi ~= lo and min(max((val - lo) / (hi - lo), 0), 1) or 1
        end
        if scale > 0.001 then
          -- two decimals: small flickers do not resend
          parts[#parts + 1] = p.pid .. ':' .. floor(scale * 100 + 0.5) / 100
        end
      end
    end
  end
  return concat(parts, ',')
end

local function updateGFX()
  local lights = lightStates()
  if lights == last then return end
  last = lights
  obj:queueGameEngineLua(string.format('if extensions.beampt then extensions.beampt.vehicleLights(%d, %q) end',
    objectId or obj:getId(), lights))
end

-- After a reset, or when GE asks again (it reloaded): sent on the next frame.
local function resend()
  last = nil
end

M.updateGFX = updateGFX
M.onReset = resend
M.resend = resend

return M
