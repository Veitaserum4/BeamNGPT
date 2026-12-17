#pragma once
#include <string>

#include <remix/remix_c.h>

// BeamNG's time of day and weather on the runtime's NUMOS sky (when the
// runtime has it). Lua reports the sun and moon each frame ('S') and the
// weather a few times a second ('W'); the render thread hands them to the
// sky. While the sky renders, its sun, moon or lightning is the scene's
// distant light, so the level's own sun light is not drawn.
// BEAMPT_SKY=0 leaves the sky off and the level's sun in charge.
namespace beampt::sky {

// Render thread, after Startup: turns the sky on (as config defaults, so the
// user's rtx.conf still decides) and forgets what the runtime was told.
void start(remixapi_Interface &api);

// Bridge thread: an 'S' line (sun azimuth and elevation, moon azimuth,
// elevation and illumination in degrees / 0..1, local clock hours, day of the
// year) and a 'W' line (cloud cover, cloud altitude km, cirrus coverage,
// cirrus altitude km, wind speed, wind direction x y, fog density, fog
// atmosphere height, rain drops).
void onSky(const char *line);
void onWeather(const char *line);

// Render thread, once per frame before lights are drawn.
void update();

// Whether the sky rendered last frame (its light replaces the level's sun).
bool rendering();

// One line for the status overlay.
std::string status();

} // namespace beampt::sky
