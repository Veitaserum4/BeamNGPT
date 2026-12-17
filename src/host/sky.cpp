#include "host/sky.h"
#include "host/log.h"

#include <windows.h>

#include <remix/remix_native_ext.h>
#include <remix/remix_sky_ext.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace beampt::sky {
namespace {

constexpr float kDegrees = 3.14159265f / 180;

struct Celestial {
  float sunAz = 0, sunEl = 0, moonAz = 0, moonEl = 0, moonIllumination = 0, hours = 12;
  int day = 0;
};
// BeamNG's weather in its own units (environment.lua's getters); negative:
// the level has no such object.
struct Weather {
  float cover = -1, altitudeKm = -1, cirrus = -1, cirrusKm = -1, wind = -1, windX = 0, windY = 0, fogDensity = -1,
        fogHeight = -1, drops = 0;
};

std::mutex g_lock;
Celestial g_celestial;
Weather g_weather;
bool g_celestialNew = false, g_weatherNew = false;
bool g_heardSky = false, g_heardWeather = false; // Lua has reported one

// Render thread.
bool g_enabled = false;
PFN_remixapi_SetSkyTimeEXT g_setTime = nullptr;
PFN_remixapi_SetSkyLightsEXT g_setLights = nullptr;
PFN_remixapi_SetSkyWeatherPresetEXT g_setPreset = nullptr;
PFN_remixapi_SetSkyWeatherFieldEXT g_setField = nullptr;
PFN_remixapi_GetSkyStateEXT g_getState = nullptr;
std::atomic<bool> g_rendering{false};
std::atomic<uint32_t> g_light{0};
// What the runtime was told last.
float g_hours = -100;
int g_day = -1;
std::string g_preset; // preset and precipitation step
struct Field {
  const char *name;
  float value;
};
constexpr int kFields = 9;
float g_fields[kFields];
bool g_fieldsSent = false;
std::string g_weatherLine = "no weather yet";

template <class Fn> Fn function(const char *name) {
  HMODULE remix = GetModuleHandleW(L"remix.dll");
  return remix ? reinterpret_cast<Fn>(GetProcAddress(remix, name)) : nullptr;
}

bool envEnabled() {
  char v[8];
  return !(GetEnvironmentVariableA("BEAMPT_SKY", v, sizeof(v)) && v[0] == '0');
}

// Toward the body: azimuth from +Y (north) toward +X (east), as the level's sun.
void toward(float azimuthDeg, float elevationDeg, float out[3]) {
  const float az = azimuthDeg * kDegrees, el = elevationDeg * kDegrees;
  out[0] = std::sin(az) * std::cos(el);
  out[1] = std::cos(az) * std::cos(el);
  out[2] = std::sin(el);
}

void applyCelestial(const Celestial &c) {
  if (g_setLights) {
    remixapi_SkyLightsEXT lights = {};
    lights.structSize = sizeof(lights);
    lights.version = 1;
    lights.flags = REMIXAPI_SKY_LIGHTS_SUN_EXT | REMIXAPI_SKY_LIGHTS_MOON_EXT;
    toward(c.sunAz, c.sunEl, lights.sunDirection);
    toward(c.moonAz, c.moonEl, lights.moonDirection);
    lights.moonPhase = -1; // from the sun, as BeamNG's illumination is
    g_setLights(&lights);
  }
  // The clock places the stars; the sun and moon are BeamNG's own above.
  // A minute's change is below what the stars show.
  if (g_setTime && (std::fabs(c.hours - g_hours) > 1.0f / 60 || c.day != g_day)) {
    remixapi_SkyTimeEXT time = {};
    time.structSize = sizeof(time);
    time.version = 1;
    time.timeOfDayHours = c.hours;
    time.dayOfYear = c.day;
    time.dayLengthMinutes = 0; // BeamNG's clock runs it
    g_setTime(&time);
    g_hours = c.hours;
    g_day = c.day;
  }
}

// BeamNG's cloud cover runs 0 to 3 (the mission editor's off, low, medium,
// high); its fog density is per metre, visibility the 2% contrast distance.
void applyWeather(const Weather &w) {
  if (!g_setPreset || !g_setField)
    return;
  const float coverage = w.cover >= 0 ? std::clamp(w.cover * 0.32f, 0.0f, 1.0f) : -1;
  const float rain = std::clamp(w.drops / 4000.0f, 0.0f, 1.0f);
  // Up to cloudy skies the weather starts from the user's own sky (the
  // profile: the menu and rtx.conf), with BeamNG's coverage, heights, wind
  // and fog over it; BeamNG has no say over what it leaves unset, such as
  // cirrus on a level without any. Grey and wet skies take NUMOS's presets,
  // whose layers and cloud types BeamNG has no fields for.
  const char *preset = "";
  if (rain > 0.5f)
    preset = "Storm";
  else if (rain > 0)
    preset = "Drizzle";
  else if (coverage >= 0.8f)
    preset = "Overcast";
  const bool cirrus = w.cirrus > 0.01f;
  const float rainStep = std::round(rain * 10) / 10;
  char key[48];
  // Cirrus leaving takes a fresh start, which drops the cirrus fields.
  std::snprintf(key, sizeof(key), "%s %.1f %d", preset, rainStep, int(cirrus));
  const bool first = g_preset.empty();
  const float ease = first ? 0.0f : 8.0f;
  if (g_preset != key) {
    g_setPreset(preset, ease, rain > 0 ? std::max(rainStep, 0.1f) : 0.0f);
    g_preset = key;
    g_fieldsSent = false; // a new preset clears the fields
    log("sky: weather %s (cloud cover %.2f, rain %.2f, cirrus %.2f)", *preset ? preset : "from the profile", w.cover,
        rain, w.cirrus);
  }
  // NaN: leave the preset's value.
  const float nan = std::nanf("");
  const float windLength = std::hypot(w.windX, w.windY);
  const Field fields[kFields] = {
      {"cloudCoverageMean", coverage >= 0 ? coverage : nan},
      {"cloudBaseHeightMeters", w.altitudeKm > 0 ? std::clamp(w.altitudeKm * 1000, 300.0f, 8000.0f) : nan},
      {"cloudCirrusEnable", cirrus ? 1.0f : nan},
      {"cloudCirrusCoverageMean", cirrus ? std::clamp(w.cirrus, 0.0f, 1.0f) : nan},
      {"cloudCirrusBaseHeightMeters", cirrus && w.cirrusKm > 0 ? std::clamp(w.cirrusKm * 1000, 5000.0f, 15000.0f) : nan},
      // BeamNG's 0 to 1.5 (off to high) as 0 to 60 m/s.
      {"cloudWindSpeed", w.wind >= 0 ? w.wind * 0.04f : nan},
      // NUMOS's angle runs from +X toward its +Z, which is the world's +Y.
      {"cloudWindDirection", windLength > 1e-4f ? std::atan2(w.windY, w.windX) / kDegrees : nan},
      {"fogVisibilityMeters", w.fogDensity >= 0 ? (w.fogDensity > 1e-7f ? std::min(3.912f / w.fogDensity, 200000.0f) : 0.0f) : nan},
      {"fogHeightFalloffMeters", w.fogHeight > 1 ? w.fogHeight : nan},
  };
  for (int i = 0; i < kFields; ++i) {
    const float v = fields[i].value;
    if (std::isnan(v))
      continue;
    if (g_fieldsSent && std::fabs(v - g_fields[i]) <= 1e-4f * std::max(1.0f, std::fabs(v)))
      continue;
    if (g_setField(fields[i].name, v, g_fieldsSent ? 4.0f : ease) != REMIXAPI_ERROR_CODE_SUCCESS && !g_fieldsSent)
      log("sky: weather field %s refused", fields[i].name);
    g_fields[i] = v;
  }
  if (!g_fieldsSent)
    log("sky: coverage %.2f, cloud base %.0f m, cirrus %.2f, wind %.3f km/s, fog visibility %.0f m (falloff %.0f m)",
        fields[0].value, fields[1].value, fields[3].value, fields[5].value, fields[7].value, fields[8].value);
  g_fieldsSent = true;
  char line[160];
  std::snprintf(line, sizeof(line), "%s, cover %.2f, fog %.0f m", *preset ? preset : "profile", coverage, fields[7].value);
  g_weatherLine = line;
}

} // namespace

void start(remixapi_Interface &api) {
  (void)api;
  g_enabled = envEnabled();
  g_hours = -100;
  g_day = -1;
  g_preset.clear();
  g_fieldsSent = false;
  g_rendering = false;
  {
    // Everything Lua reported is new to a (re)started runtime.
    std::lock_guard<std::mutex> guard(g_lock);
    g_celestialNew = g_heardSky;
    g_weatherNew = g_heardWeather;
  }
  if (!g_enabled) {
    log("sky: off (BEAMPT_SKY=0)");
    return;
  }
  g_setTime = function<PFN_remixapi_SetSkyTimeEXT>("remixapi_SetSkyTimeEXT");
  g_setLights = function<PFN_remixapi_SetSkyLightsEXT>("remixapi_SetSkyLightsEXT");
  g_setPreset = function<PFN_remixapi_SetSkyWeatherPresetEXT>("remixapi_SetSkyWeatherPresetEXT");
  g_setField = function<PFN_remixapi_SetSkyWeatherFieldEXT>("remixapi_SetSkyWeatherFieldEXT");
  g_getState = function<PFN_remixapi_GetSkyStateEXT>("remixapi_GetSkyStateEXT");
  const auto setDefault = function<PFN_remixapi_SetConfigDefaultEXT>("remixapi_SetConfigDefaultEXT");
  if (!g_getState || !setDefault) {
    log("sky: this runtime has no NUMOS sky API");
    g_enabled = false;
    return;
  }
  // Defaults, so a user's rtx.conf still turns the sky off or changes the axis.
  setDefault("rtx.native.sky.enabled", "1");
  setDefault("rtx.native.pathtrace.volumetricUpAxis", "2"); // BeamNG is Z-up
  setDefault("rtx.native.pathtrace.sceneScale", "1");       // and in metres
  log("sky: NUMOS sky on (time %s, weather %s)", g_setTime ? "yes" : "no", g_setPreset ? "yes" : "no");
}

void onSky(const char *line) {
  Celestial c;
  if (std::sscanf(line + 1, "%f %f %f %f %f %f %d", &c.sunAz, &c.sunEl, &c.moonAz, &c.moonEl, &c.moonIllumination,
                  &c.hours, &c.day) != 7)
    return;
  std::lock_guard<std::mutex> guard(g_lock);
  g_celestial = c;
  g_celestialNew = g_heardSky = true;
}

void onWeather(const char *line) {
  Weather w;
  if (std::sscanf(line + 1, "%f %f %f %f %f %f %f %f %f %f", &w.cover, &w.altitudeKm, &w.cirrus, &w.cirrusKm, &w.wind,
                  &w.windX, &w.windY, &w.fogDensity, &w.fogHeight, &w.drops) != 10)
    return;
  {
    // BeamNG's own values, logged when they change.
    static std::string last;
    std::string text = line + 1;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.pop_back();
    if (text != last) {
      last = text;
      log("sky: BeamNG weather: cover, altitude km, cirrus, cirrus km, wind, wind x y, fog, fog height, drops:%s",
          text.c_str());
    }
  }
  std::lock_guard<std::mutex> guard(g_lock);
  g_weather = w;
  g_weatherNew = g_heardWeather = true;
}

void update() {
  if (!g_enabled) {
    g_rendering = false;
    return;
  }
  Celestial c;
  Weather w;
  bool celestial = false, weather = false;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    celestial = g_celestialNew;
    weather = g_weatherNew;
    if (celestial)
      g_celestialNew = false;
    if (weather)
      g_weatherNew = false;
    c = g_celestial;
    w = g_weather;
  }
  if (celestial)
    applyCelestial(c);
  if (weather)
    applyWeather(w);
  remixapi_SkyStateEXT state = {};
  state.structSize = sizeof(state);
  state.version = 1;
  if (g_getState(&state) == REMIXAPI_ERROR_CODE_SUCCESS) {
    const bool was = g_rendering.load();
    g_rendering = (state.flags & 2u) != 0;
    g_light = state.light;
    if (was != g_rendering.load())
      log("sky: %s", g_rendering ? "rendering; the level's sun light is off" : "not rendering; the level's sun is back");
  } else {
    g_rendering = false;
  }
}

bool rendering() { return g_rendering.load(); }

std::string status() {
  if (!g_enabled)
    return "sky off";
  static const char *lights[] = {"none", "sun", "moon", "lightning"};
  const uint32_t light = g_light.load();
  return std::string(g_rendering ? "sky on" : "sky idle") + " (" + (light < 4 ? lights[light] : "?") + "; " + g_weatherLine +
         ")";
}

} // namespace beampt::sky
