#include "host/bridge_udp.h"
#include <cmath>
#include "host/level_world.h"
#include "host/log.h"
#include "host/remix_host.h"
#include "host/sky.h"
#include "host/vehicles.h"

#include <sstream>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace beampt::bridge {
namespace {

uint16_t port() {
  char v[16];
  if (GetEnvironmentVariableA("BEAMPT_PORT", v, sizeof(v)))
    if (const int p = std::atoi(v); p > 0 && p < 65536)
      return uint16_t(p);
  return 47811;
}

void handle(char *buf) {
  static uint64_t cameras = 0;
  switch (buf[0]) {
    case 'C': {
      float p[3], q[4], fov;
      if (std::sscanf(buf + 1, "%f %f %f %f %f %f %f %f", &p[0], &p[1], &p[2], &q[0], &q[1], &q[2], &q[3], &fov) == 8) {
        host::setCamera(p, q, fov, 0.1f, 20000.0f);
        if (++cameras == 1)
          log("bridge: first camera (%.1f %.1f %.1f, fov %.1f)", p[0], p[1], p[2], fov);
      }
      break;
    }
    case 'V': {
      float p[3], f[3], u[3], fov;
      if (std::sscanf(buf + 1, "%f %f %f %f %f %f %f %f %f %f", &p[0], &p[1], &p[2], &f[0], &f[1], &f[2], &u[0], &u[1],
                      &u[2], &fov) == 10) {
        host::setCameraAxes(p, f, u, fov, 0.1f, 20000.0f);
        if (++cameras == 1)
          log("bridge: first camera (%.1f %.1f %.1f, fov %.1f)", p[0], p[1], p[2], fov);
      }
      break;
    }
    case 'L': {
      std::string dir = buf + 1;
      while (!dir.empty() && (dir.front() == ' '))
        dir.erase(dir.begin());
      while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r' || dir.back() == ' '))
        dir.pop_back();
      log("bridge: level %s", dir.c_str());
      world::requestLoad(dir);
      break;
    }
    case 'U':
      log("bridge: level ended");
      world::requestLoad("");
      vehicles::clear();
      break;
    case 'N': { // N id model|material|material...
      int id = 0;
      int used = 0;
      if (std::sscanf(buf + 1, "%d %n", &id, &used) < 1)
        break;
      std::vector<std::string> fields;
      std::string rest = buf + 1 + used, field;
      std::stringstream ss(rest);
      while (std::getline(ss, field, '|'))
        fields.push_back(field);
      const std::string model = fields.empty() ? std::string() : fields.front();
      if (!fields.empty())
        fields.erase(fields.begin());
      // Three paints of seven numbers (r g b as the jbeam gives them, sRGB;
      // metallic roughness clearcoat clearcoatRoughness), or one colour.
      vehicles::Paints paints;
      if (!fields.empty()) {
        std::istringstream ps(fields.front());
        for (auto &p : paints) {
          float v[7] = {1, 1, 1, 1, 1, 1, 1};
          int got = 0;
          while (got < 7 && ps >> v[got])
            ++got;
          if (got < 3)
            break;
          for (int c = 0; c < 3; ++c)
            p.color[c] = v[c] <= 0.04045f ? v[c] / 12.92f : std::pow((v[c] + 0.055f) / 1.055f, 2.4f);
          if (got == 7) {
            p.metallic = v[3];
            p.roughness = v[4];
            p.clearCoat = v[5];
            p.clearCoatRoughness = v[6];
          }
        }
        fields.erase(fields.begin());
      }
      log("bridge: vehicle %d (%s): %zu materials, paint %.2f %.2f %.2f (metallic %.2f, roughness %.2f, clear coat %.2f, "
          "%.2f)",
          id, model.c_str(), fields.size(), paints[0].color[0], paints[0].color[1], paints[0].color[2],
          paints[0].metallic, paints[0].roughness, paints[0].clearCoat, paints[0].clearCoatRoughness);
      vehicles::onNames(id, model, std::move(fields), paints);
      break;
    }
    case 'P': { // P id first start count material ...
      std::istringstream ss(buf + 1);
      int id = 0, first = 0;
      ss >> id >> first;
      std::vector<vehicles::Primitive> prims;
      vehicles::Primitive p;
      int switches = 0;
      while (ss >> p.start >> p.count >> p.material >> switches) {
        p.switches = switches != 0;
        prims.push_back(p);
      }
      vehicles::onPrimitives(id, first != 0, prims);
      break;
    }
    case 'M': { // M id (primitive material)...: switched materials
      std::istringstream ss(buf + 1);
      int id = 0;
      ss >> id;
      std::vector<std::pair<uint32_t, uint32_t>> materials;
      uint32_t primitive = 0, material = 0;
      while (ss >> primitive >> material)
        materials.push_back({primitive, material});
      vehicles::onMaterials(id, materials);
      break;
    }
    case 'J': { // J id count (pid spot r g b brightness range inner outer radius cookie)...: light props
      std::istringstream ss(buf + 1);
      int id = 0;
      size_t count = 0;
      ss >> id >> count;
      std::vector<vehicles::LightDef> lights;
      vehicles::LightDef l;
      int spot = 0;
      while (lights.size() < count && ss >> l.pid >> spot >> l.color[0] >> l.color[1] >> l.color[2] >> l.brightness >>
                                          l.range >> l.innerAngle >> l.outerAngle >> l.sourceRadius >> l.cookie) {
        l.spot = spot != 0;
        if (l.cookie == "-")
          l.cookie.clear();
        lights.push_back(l);
      }
      vehicles::onLightDefs(id, std::move(lights));
      break;
    }
    case 'O': { // O id count (pid x y z dx dy dz ux uy uz brightness)...: lit lights, every frame
      std::istringstream ss(buf + 1);
      int id = 0;
      size_t count = 0;
      ss >> id >> count;
      std::vector<vehicles::LitLight> lit;
      vehicles::LitLight l;
      while (lit.size() < count && ss >> l.pid >> l.position[0] >> l.position[1] >> l.position[2] >> l.direction[0] >>
                                       l.direction[1] >> l.direction[2] >> l.up[0] >> l.up[1] >> l.up[2] >> l.scale)
        lit.push_back(l);
      vehicles::onLitLights(id, std::move(lit));
      break;
    }
    case 'G': { // G id seq vertices indices positions normals texcoords indices x y z (addresses in hex)
      int id = 0;
      unsigned seq = 0, nv = 0, ni = 0;
      unsigned long long pos = 0, nrm = 0, uv = 0, idx = 0;
      float p[3] = {}, f[3] = {0, -1, 0}, u[3] = {0, 0, 1};
      // Addresses are hexadecimal (no 0x); then position, forward, up.
      if (std::sscanf(buf + 1, "%d %u %u %u %llx %llx %llx %llx %f %f %f %f %f %f %f %f %f", &id, &seq, &nv, &ni, &pos,
                      &nrm, &uv, &idx, &p[0], &p[1], &p[2], &f[0], &f[1], &f[2], &u[0], &u[1], &u[2]) >= 11)
        vehicles::onGeometry(id, seq, nv, ni, pos, nrm, uv, idx, p, f, u);
      break;
    }
    case 'S': // the sun and moon, every frame
      sky::onSky(buf);
      break;
    case 'W': // the weather, a few times a second
      sky::onWeather(buf);
      break;
    case 'D':
      log("lua: %s", buf + 2);
      break;
    case 'T': { // T id x y z fx fy fz ux uy uz: a vehicle's live pose
      int id = 0;
      float p[3], f[3], u[3];
      if (std::sscanf(buf + 1, "%d %f %f %f %f %f %f %f %f %f", &id, &p[0], &p[1], &p[2], &f[0], &f[1], &f[2], &u[0], &u[1],
                      &u[2]) == 10)
        vehicles::onPose(id, p, f, u);
      break;
    }
    case 'X': {
      int id = 0;
      if (std::sscanf(buf + 1, "%d", &id) == 1) {
        log("bridge: vehicle %d removed", id);
        vehicles::onRemoved(id);
      }
      break;
    }
    default:
      break;
  }
}

void receive() {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    log("bridge: WSAStartup failed");
    return;
  }
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  // Vehicle primitive lists arrive as bursts of datagrams.
  int receiveBuffer = 8 << 20;
  setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&receiveBuffer), sizeof(receiveBuffer));
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port());
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    log("bridge: cannot bind 127.0.0.1:%u (error %d)", unsigned(port()), WSAGetLastError());
    return;
  }
  log("bridge: listening on 127.0.0.1:%u", unsigned(port()));
  static char packet[65536];
  for (;;) {
    const int n = recv(s, packet, sizeof(packet) - 1, 0);
    if (n <= 0)
      continue;
    packet[n] = 0;
    if (packet[0] == 'F') {
      // A frame: the camera and the vehicle poses, one per line, applied as one.
      std::lock_guard<std::mutex> frame(host::frameLock());
      char *line = packet + 1;
      while (line && *line) {
        while (*line == '\n')
          ++line;
        char *next = std::strchr(line, '\n');
        if (next)
          *next++ = 0;
        if (*line)
          handle(line);
        line = next;
      }
      continue;
    }
    handle(packet);
  }
}

} // namespace

void start() {
  static std::once_flag once;
  std::call_once(once, [] { std::thread(receive).detach(); });
}

} // namespace beampt::bridge
