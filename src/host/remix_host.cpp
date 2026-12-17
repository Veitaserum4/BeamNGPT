#include "host/remix_host.h"
#include "host/level_world.h"
#include "host/log.h"
#include "host/remix_ui.h"
#include "host/sky.h"
#include "host/vehicles.h"
#include "layer/ui_capture.h"

#include <remix/remix_native_ext.h>

#include <remix/remix_c.h>

#include <atomic>
#include <filesystem>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <vector>
#include <string>

namespace beampt::host {
namespace {

thread_local bool t_creatingRemix = false;
std::atomic<HWND> g_window{nullptr};
remixapi_Interface g_api = {};
bool g_started = false, g_failed = false;
HWND g_startedWindow = nullptr; // the window Remix runs on
uint64_t g_frames = 0;

struct Camera {
  float position[3] = {};
  float quat[4] = {0, 0, 0, 1};
  float fovY = 60, nearPlane = 0.1f, farPlane = 20000;
  bool valid = false;
  bool axes = false; // forward/up given directly (not the quaternion)
  float forward[3] = {0, 1, 0}, up[3] = {0, 0, 1};
  uint64_t updates = 0;
};
std::mutex g_cameraLock;
Camera g_camera;

std::string g_status = "waiting for the game's first present";
std::mutex g_statusLock;

// <install>\Bin64\BeamNG.drive.x64.exe -> <install>
std::string installDir() {
  char overrideDir[MAX_PATH];
  if (GetEnvironmentVariableA("BEAMPT_GAME_DIR", overrideDir, sizeof(overrideDir)) && overrideDir[0])
    return overrideDir;
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring p = exe;
  for (int i = 0; i < 2; ++i)
    p = p.substr(0, p.find_last_of(L"\\/"));
  char utf8[MAX_PATH * 3];
  WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
  return utf8;
}

void rotate(const float q[4], const float v[3], float out[3]) {
  // v' = v + 2w(q x v) + 2 q x (q x v)
  const float x = q[0], y = q[1], z = q[2], w = q[3];
  const float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
  out[0] = v[0] + w * tx + (y * tz - z * ty);
  out[1] = v[1] + w * ty + (z * tx - x * tz);
  out[2] = v[2] + w * tz + (x * ty - y * tx);
}

// A first run: BeamPT's OpenRemix settings (openremix-defaults beside the
// layer: profiles/Default.conf and the state.conf that selects it) become the
// game's, where the runtime keeps them (<game folder>/openremix, or
// REMIX_CONFIG_DIR). Never over a configuration the user already has.
void installDefaultSettings() {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path target;
  if (const char *dir = std::getenv("REMIX_CONFIG_DIR"); dir && *dir)
    target = fs::u8path(dir);
  else
    target = fs::current_path(ec) / "openremix";
  const fs::path source = fs::path(moduleDir()) / "openremix-defaults";
  if (ec || !fs::exists(source / "state.conf", ec))
    return;
  if (fs::exists(target / "state.conf", ec) || fs::exists(target / "profiles", ec)) {
    log("host: OpenRemix settings at %s kept", target.u8string().c_str());
    return;
  }
  fs::create_directories(target, ec);
  fs::copy(source, target, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
  log("host: BeamPT's default OpenRemix settings %s %s", ec ? "could not be installed in" : "installed in",
      target.u8string().c_str());
}

bool start() {
  const HWND window = g_window.load();
  if (!window) {
    log("host: no game window yet");
    return false;
  }
  world::setInstallDir(installDir());
  vehicles::setInstallDir(installDir());
  installDefaultSettings();
  const std::wstring dll = moduleDir() + L"\\openremix\\remix.dll";
  // Its dependencies (SDL3, NRD, DLSS...) sit beside it.
  static bool loaded = false;
  if (!loaded && !LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
    log("host: FAILED to load openremix\\remix.dll (error %lu)", GetLastError());
    return false;
  }
  remixapi_HMODULE lib = nullptr;
  if (const auto status = remixapi_lib_loadRemixDllAndInitialize(dll.c_str(), &g_api, &lib);
      status != REMIXAPI_ERROR_CODE_SUCCESS) {
    log("host: remixapi initialization FAILED (%d)", int(status));
    return false;
  }
  loaded = true;
  remixapi_StartupInfo startup = {};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
  startup.hwnd = window;
  const auto gameProc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
  log("host: Startup on window %p (window thread %lu, present thread %lu)", static_cast<void *>(window),
      GetWindowThreadProcessId(window, nullptr), GetCurrentThreadId());
  t_creatingRemix = true;
  const auto status = g_api.Startup(&startup);
  t_creatingRemix = false;
  if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
    log("host: Startup FAILED (%d)", int(status));
    return false;
  }
  remix_ui::install(window, &g_api, gameProc);
  sky::start(g_api);
  if (char v[8]; GetEnvironmentVariableA("BEAMPT_GPU_TIMERS", v, sizeof(v)) && v[0] == '1' && g_api.SetConfigVariable)
    g_api.SetConfigVariable("rtx.native.gpuPassTimers", "1");
  g_startedWindow = window;
  log("host: OpenRemix running");
  // Smoke tests without the game (any Vulkan app): load a level at start.
  char test[128];
  if (GetEnvironmentVariableA("BEAMPT_TEST_LEVEL", test, sizeof(test)) && test[0])
    world::requestLoad(test);
  return true;
}

// BeamNG's CEF UI (layer/ui_capture.h) over the frame: one full-screen quad,
// premultiplied alpha as CEF paints it.
void submitUi() {
  RECT rect = {};
  GetClientRect(g_window.load(), &rect);
  const uint32_t w = uint32_t(std::max<LONG>(rect.right - rect.left, 1)), h = uint32_t(std::max<LONG>(rect.bottom - rect.top, 1));
  static std::vector<uint8_t> pixels;
  static uint32_t uiWidth = 0, uiHeight = 0;
  static uint64_t uploads = 0;
  bool hasUi = false;
  constexpr remixapi_UITextureHandle kUiTexture = 0xBEA4;
  if (ui::takeFrame(pixels, uiWidth, uiHeight, hasUi) && g_api.RegisterUITexture) {
    if (g_api.RegisterUITexture(kUiTexture, uiWidth, uiHeight, REMIXAPI_FORMAT_B8G8R8A8_UNORM, pixels.data(),
                                pixels.size()) != REMIXAPI_ERROR_CODE_SUCCESS)
      log("host: RegisterUITexture failed (%ux%u)", uiWidth, uiHeight);
    else if (++uploads == 1)
      log("host: UI texture %ux%u registered", uiWidth, uiHeight);
  }
  if (!hasUi || !uiWidth || !g_api.SubmitUIDrawList)
    return;
  const float fw = float(w), fh = float(h);
  const remixapi_UIVertex vertices[4] = {
      {0, 0, 0, 0, 0, 0xFFFFFFFFu}, {fw, 0, 0, 1, 0, 0xFFFFFFFFu}, {0, fh, 0, 0, 1, 0xFFFFFFFFu}, {fw, fh, 0, 1, 1, 0xFFFFFFFFu}};
  const uint32_t indices[6] = {0, 1, 2, 2, 1, 3};
  remixapi_UIDrawCommand command = {};
  command.textureId = kUiTexture;
  command.indexCount = 6;
  // Vulkan factors: ONE, ONE_MINUS_SRC_ALPHA.
  command.flags = REMIXAPI_UI_NATIVE_CUSTOM_BLEND | REMIXAPI_UI_NATIVE_LINEAR | (1u << REMIXAPI_UI_NATIVE_SRC_BLEND_SHIFT) |
                  (7u << REMIXAPI_UI_NATIVE_DST_BLEND_SHIFT);
  remixapi_UIDrawList list = {};
  list.sType = REMIXAPI_STRUCT_TYPE_UI_DRAW_LIST;
  list.displayWidth = w;
  list.displayHeight = h;
  list.pVertices = vertices;
  list.vertexCount = 4;
  list.pIndices = indices;
  list.indexCount = 6;
  list.pCommands = &command;
  list.commandCount = 1;
  if (g_api.SubmitUIDrawList(&list) != REMIXAPI_ERROR_CODE_SUCCESS) {
    static bool warned = false;
    if (!warned)
      log("host: SubmitUIDrawList refused the UI quad");
    warned = true;
  }
}

// The panel's shortcut, polled (present thread = the thread that ran
// Startup), only while the game window has focus. The host owns it: the
// window never forwards Alt+X to the runtime (remix_ui), whose own shortcut
// would otherwise toggle the panel again, out of step.
void pollPanelHotkey() {
  static bool wasDown = false;
  const HWND window = g_window.load();
  const bool focused = window && GetForegroundWindow() == window;
  const bool down = focused && (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState('X') & 0x8000);
  if (down && !wasDown) {
    log("host: Alt+X: toggling the OpenRemix panel");
    remix_ui::togglePanel();
  }
  wasDown = down;
  remix_ui::pollInput();
}

void setupCamera() {
  Camera c;
  {
    std::lock_guard<std::mutex> guard(g_cameraLock);
    c = g_camera;
  }
  if (!c.valid && !world::spawnPoint(c.position))
    return;
  if (!c.valid)
    c.position[2] += 2;
  world::setViewer(c.position);
  RECT rect = {};
  GetClientRect(g_window.load(), &rect);
  const float aspect =
      rect.right > rect.left && rect.bottom > rect.top ? float(rect.right - rect.left) / float(rect.bottom - rect.top) : 16.0f / 9;
  static const float xAxis[3] = {1, 0, 0}, yAxis[3] = {0, 1, 0}, zAxis[3] = {0, 0, 1};
  float right[3], forward[3], up[3];
  if (c.axes) {
    std::memcpy(forward, c.forward, sizeof(forward));
    std::memcpy(up, c.up, sizeof(up));
    right[0] = forward[1] * up[2] - forward[2] * up[1];
    right[1] = forward[2] * up[0] - forward[0] * up[2];
    right[2] = forward[0] * up[1] - forward[1] * up[0];
  } else {
    rotate(c.quat, xAxis, right);
    rotate(c.quat, yAxis, forward);
    rotate(c.quat, zAxis, up);
  }
  remixapi_CameraInfoParameterizedEXT p = {};
  p.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
  p.position = {c.position[0], c.position[1], c.position[2]};
  p.forward = {forward[0], forward[1], forward[2]};
  p.up = {up[0], up[1], up[2]};
  p.right = {right[0], right[1], right[2]};
  p.fovYInDegrees = std::isfinite(c.fovY) && c.fovY > 1 && c.fovY < 179 ? c.fovY : 60;
  p.aspect = aspect;
  p.nearPlane = c.nearPlane > 0 ? c.nearPlane : 0.1f;
  p.farPlane = c.farPlane > p.nearPlane ? c.farPlane : 20000;
  // Under water: the camera sees through the water's body, fading to its
  // colour as the surface does (BEAMPT_UNDERWATER=0: not sent).
  static const bool underwater = [] {
    char v[8];
    return !(GetEnvironmentVariableA("BEAMPT_UNDERWATER", v, sizeof(v)) && v[0] == '0');
  }();
  remixapi_CameraMediumEXT medium = {};
  medium.sType = REMIXAPI_STRUCT_TYPE_CAMERA_MEDIUM_EXT;
  remixapi_CameraMediumFogEXT mediumFog = {};
  mediumFog.sType = REMIXAPI_STRUCT_TYPE_CAMERA_MEDIUM_FOG_EXT;
  float waterColor[3], fogEnd = 0;
  if (underwater && world::waterAt(c.position, waterColor, fogEnd)) {
    medium.inside = 1;
    medium.transmittanceColor = {waterColor[0], waterColor[1], waterColor[2]};
    medium.transmittanceMeasurementDistance = std::max(fogEnd, 0.1f);
    mediumFog.fogEnd = std::max(fogEnd, 0.1f);
    medium.pNext = &mediumFog;
    p.pNext = &medium;
  }
  remixapi_CameraInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  info.pNext = &p;
  info.type = REMIXAPI_CAMERA_TYPE_WORLD;
  g_api.SetupCamera(&info);
}

template <class F> F remixFunction(const char *name) {
  return reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"remix.dll"), name));
}

// The runtime's own measurements, every five seconds: the GPU passes of the
// newest measured frame (when the GPU pass timers are on), the frame's
// draw and instance counts, uploads, and acceleration structure work.
void logPerformance() {
  static const auto breakdown = remixFunction<PFN_remixapi_GetFrameBreakdownEXT>("remixapi_GetFrameBreakdownEXT");
  static const auto performance = remixFunction<PFN_remixapi_GetFramePerformanceEXT>("remixapi_GetFramePerformanceEXT");
  static const auto tracing = remixFunction<PFN_remixapi_GetTracingStatisticsEXT>("remixapi_GetTracingStatisticsEXT");
  static const auto passes = remixFunction<PFN_remixapi_GetGpuPassTimingsEXT>("remixapi_GetGpuPassTimingsEXT");
  if (breakdown && performance) {
    remixapi_FrameBreakdownEXT b = {};
    b.structSize = sizeof(b);
    remixapi_FramePerformanceEXT p = {};
    p.structSize = sizeof(p);
    if (breakdown(&b) == REMIXAPI_ERROR_CODE_SUCCESS && performance(&p) == REMIXAPI_ERROR_CODE_SUCCESS)
      log("perf: cpu present %.2f ms (record %.2f, geometry %.2f, upload %.2f, accel %.2f, surfaces %.2f, tables %.2f); "
          "%llu trace instances, %llu surfaces, %llu primary draws; upload %.2f MB, %llu geometry conversions",
          p.presentMilliseconds, p.recordMilliseconds, p.geometryMilliseconds, p.uploadMilliseconds,
          p.accelerationMilliseconds, b.traceSurfacesMilliseconds, b.tableMilliseconds,
          static_cast<unsigned long long>(b.traceInstances), static_cast<unsigned long long>(b.traceSurfaces),
          static_cast<unsigned long long>(b.primaryDraws), double(p.uploadBytes) / (1 << 20),
          static_cast<unsigned long long>(p.geometryConversions));
  }
  if (tracing) {
    remixapi_TracingStatisticsEXT t = {};
    t.structSize = sizeof(t);
    if (tracing(&t) == REMIXAPI_ERROR_CODE_SUCCESS)
      log("perf: totals: %llu BLAS builds, %llu refits; static TLAS %llu builds; dynamic TLAS %llu builds, %llu refits "
          "(reason %u); GPU build %.2f ms, trace %.2f ms",
          static_cast<unsigned long long>(t.blasBuilds), static_cast<unsigned long long>(t.blasRefits),
          static_cast<unsigned long long>(t.staticTlasBuilds), static_cast<unsigned long long>(t.dynamicTlasBuilds),
          static_cast<unsigned long long>(t.dynamicTlasRefits), t.dynamicRebuildReason, t.gpuBuildMilliseconds,
          t.gpuTraceMilliseconds);
  }
  if (passes) {
    static remixapi_GpuPassTimingsEXT t;
    std::memset(&t, 0, sizeof(t));
    t.structSize = sizeof(t);
    if (passes(&t) != REMIXAPI_ERROR_CODE_SUCCESS || !t.available) {
      log("perf: GPU pass timers off");
      return;
    }
    std::string line;
    char item[128];
    for (uint32_t i = 0; i < t.passCount; ++i) {
      const auto &pass = t.passes[i];
      if (pass.selfMilliseconds < 0.25)
        continue;
      std::snprintf(item, sizeof(item), "\n    %-56s %6.2f ms (self %6.2f) %ux%u", pass.name, pass.milliseconds,
                    pass.selfMilliseconds, pass.width, pass.height);
      line += item;
    }
    log("perf: GPU frame %.2f ms (untimed %.2f), render %ux%u, output %ux%u:%s", t.frameMilliseconds,
        t.untimedMilliseconds, t.renderWidth, t.renderHeight, t.outputWidth, t.outputHeight, line.c_str());
  }
}

} // namespace

bool creatingRemix() { return t_creatingRemix; }
void shutdown();

void setGameWindow(HWND window) {
  // BeamNG also makes surfaces on short-lived invisible windows: Remix stays
  // on its window while that one exists (GameEngineMainWindow lives for the
  // whole session).
  const HWND current = g_window.load();
  if (current == window)
    return;
  if (current && IsWindow(current)) {
    log("host: surface on secondary window %p (game window stays %p)", static_cast<void *>(window),
        static_cast<void *>(current));
    return;
  }
  g_window = window;
  log("host: game window %p", static_cast<void *>(window));
}

HWND gameWindow() { return g_window.load(); }

void onGamePresent() {
  if (g_failed)
    return;
  // The game moved to another window (its loading window, then the game
  // window): Remix follows it.
  if (g_started && g_window.load() != g_startedWindow) {
    log("host: game window changed %p -> %p: restarting OpenRemix", static_cast<void *>(g_startedWindow),
        static_cast<void *>(g_window.load()));
    shutdown();
  }
  if (!g_started) {
    if (!start()) {
      g_failed = true;
      std::lock_guard<std::mutex> guard(g_statusLock);
      g_status = "OpenRemix failed to start (see beampt.log)";
      return;
    }
    g_started = true;
  }
  static const double budget = [] {
    char v[16];
    return GetEnvironmentVariableA("BEAMPT_LOAD_BUDGET_MS", v, sizeof(v)) ? std::atof(v) : 6.0;
  }();
  pollPanelHotkey();
  sky::update();
  world::update(g_api, budget);
  {
    // Vehicle poses and the camera of one game frame (see frameLock).
    std::lock_guard<std::mutex> frame(frameLock());
    vehicles::update(g_api);
    setupCamera();
  }
  // The retained scene instances (level statics, vehicles), once a frame.
  static const auto drawScene = reinterpret_cast<PFN_remixapi_DrawSceneInstancesEXT>(
      GetProcAddress(GetModuleHandleW(L"remix.dll"), "remixapi_DrawSceneInstancesEXT"));
  if (drawScene)
    drawScene(nullptr);
  submitUi();
  remixapi_PresentInfo present = {};
  present.sType = REMIXAPI_STRUCT_TYPE_PRESENT_INFO;
  g_api.Present(&present);
  ++g_frames;
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (now - last > std::chrono::seconds(5)) {
    last = now;
    Camera cam;
    {
      std::lock_guard<std::mutex> guard(g_cameraLock);
      cam = g_camera;
    }
    const std::string world = world::status() + " | " + vehicles::status() + " | " + sky::status();
    log("host: frame %llu, camera updates %llu at (%.1f %.1f %.1f) fwd (%.2f %.2f %.2f) fov %.1f; %s",
        static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(cam.updates), cam.position[0],
        cam.position[1], cam.position[2], cam.forward[0], cam.forward[1], cam.forward[2], cam.fovY, world.c_str());
    logPerformance();
    std::lock_guard<std::mutex> guard(g_statusLock);
    g_status = world;
  }
}

void shutdown() {
  if (!g_started)
    return;
  log("host: game device destroyed after %llu frames: shutting OpenRemix down", static_cast<unsigned long long>(g_frames));
  remix_ui::uninstall();
  world::releaseAll(g_api);
  vehicles::releaseAll(g_api);
  g_api.Shutdown();
  g_started = false;
}

void setCamera(const float position[3], const float quat[4], float fovYDeg, float nearPlane, float farPlane) {
  std::lock_guard<std::mutex> guard(g_cameraLock);
  std::memcpy(g_camera.position, position, sizeof(g_camera.position));
  std::memcpy(g_camera.quat, quat, sizeof(g_camera.quat));
  g_camera.fovY = fovYDeg;
  g_camera.nearPlane = nearPlane;
  g_camera.farPlane = farPlane;
  g_camera.axes = false;
  g_camera.valid = true;
  ++g_camera.updates;
}

void setCameraAxes(const float position[3], const float forward[3], const float up[3], float fovYDeg, float nearPlane,
                   float farPlane) {
  std::lock_guard<std::mutex> guard(g_cameraLock);
  std::memcpy(g_camera.position, position, sizeof(g_camera.position));
  std::memcpy(g_camera.forward, forward, sizeof(g_camera.forward));
  std::memcpy(g_camera.up, up, sizeof(g_camera.up));
  g_camera.axes = true;
  g_camera.fovY = fovYDeg;
  g_camera.nearPlane = nearPlane;
  g_camera.farPlane = farPlane;
  g_camera.valid = true;
  ++g_camera.updates;
}

std::mutex &frameLock() {
  static std::mutex lock;
  return lock;
}

const char *statusLine() {
  static thread_local std::string copy;
  std::lock_guard<std::mutex> guard(g_statusLock);
  copy = g_status;
  return copy.c_str();
}

} // namespace beampt::host
