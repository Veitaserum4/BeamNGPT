#include "level/scene.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <unordered_map>

namespace beampt::scene {
namespace {

// "1 2 3" or [1, 2, 3] into n floats; false if fewer were found.
bool floats(const json::Value &v, float *out, int n) {
  if (v.isArray()) {
    if (int(v.size()) < n)
      return false;
    for (int i = 0; i < n; ++i)
      out[i] = float(v[size_t(i)].asNumber());
    return true;
  }
  if (v.isString()) {
    const char *s = v.string.c_str();
    for (int i = 0; i < n; ++i) {
      char *stop = nullptr;
      out[i] = std::strtof(s, &stop);
      if (stop == s)
        return false;
      s = stop;
    }
    return true;
  }
  return false;
}

bool hiddenObject(const json::Value &o) {
  // isRenderEnabled is false on most TSStatics (instanced rendering), not a visibility flag.
  return o["hidden"].asBool(false) || !o["enabled"].asBool(true);
}

struct Builder {
  const vfs::FileSystem &fs;
  Level &level;
  std::map<std::string, uint32_t> counts;

  void object(const json::Value &o, const Transform &parent, int depth) {
    const std::string cls = o["class"].asString();
    ++counts[cls];
    if (hiddenObject(o)) {
      ++level.skippedHidden;
      return;
    }
    const Transform local = objectTransform(o);
    if (cls == "TSStatic") {
      StaticShape s;
      s.shape = vfs::FileSystem::resolve(level.dir, o["shapeName"].asString());
      s.transform = Transform::compose(parent, local);
      s.name = o["name"].asString();
      if (!s.shape.empty())
        level.statics.push_back(std::move(s));
    } else if (cls == "TerrainBlock") {
      Terrain t;
      t.file = vfs::FileSystem::resolve(level.dir, o["terrainFile"].asString());
      floats(o["position"], t.position, 3);
      t.squareSize = float(o["squareSize"].asNumber(1));
      t.maxHeight = float(o["maxHeight"].asNumber(2048));
      // The .terrain.json beside the .ter names its materials (layer order).
      std::string meta = t.file;
      if (meta.size() > 4 && meta.compare(meta.size() - 4, 4, ".ter") == 0) {
        meta.replace(meta.size() - 4, 4, ".terrain.json");
        std::string text;
        json::Value v;
        if (fs.readText(meta, text) && json::parse(text, v))
          for (const auto &m : v["materials"].array)
            t.materials.push_back(m.asString());
      }
      level.terrains.push_back(std::move(t));
    } else if (cls == "GroundPlane") {
      GroundPlane g;
      g.material = o["material"].asString();
      float p[3] = {};
      floats(o["position"], p, 3);
      g.z = p[2];
      g.squareSize = float(o["squareSize"].asNumber(128));
      g.scaleU = float(o["scaleU"].asNumber(1));
      g.scaleV = float(o["scaleV"].asNumber(1));
      level.groundPlanes.push_back(std::move(g));
    } else if (cls == "WaterPlane" || cls == "WaterBlock" || cls == "River") {
      water(o, Transform::compose(parent, local), cls);
    } else if (cls == "SpawnSphere") {
      Spawn s;
      s.name = o["name"].asString();
      floats(o["position"], s.position, 3);
      level.spawns.push_back(std::move(s));
    } else if (cls == "ScatterSky") {
      level.sun.present = true;
      level.sun.azimuth = float(o["azimuth"].asNumber(0));
      level.sun.elevation = float(o["elevation"].asNumber(45));
      float c[4] = {1, 1, 1, 1};
      if (floats(o["sunScale"], c, 3))
        std::memcpy(level.sun.color, c, sizeof(level.sun.color));
      level.sun.brightness = float(o["brightness"].asNumber(1));
    } else if (cls == "LevelInfo") {
      float c[4];
      if (floats(o["fogColor"], c, 3))
        std::memcpy(level.fog.color, c, sizeof(level.fog.color));
      level.fog.density = float(o["fogDensity"].asNumber(0));
      level.fog.visibleDistance = float(o["visibleDistance"].asNumber(2000));
    } else if (cls == "Prefab") {
      prefab(o, Transform::compose(parent, local), depth);
    }
    // Legacy prefab children (TorqueScript files).
    for (const auto &child : o["__children"].array)
      object(child, cls == "Prefab" ? Transform::compose(parent, local) : parent, depth + 1);
  }

  // A colour as BeamNG writes them: 0-255 (or 0-1) numbers, or a name.
  static bool color(const json::Value &v, float out[3]) {
    float c[4] = {0, 0, 0, 1};
    if (v.isString() && !v.string.empty() && !std::isdigit(static_cast<unsigned char>(v.string[0])) &&
        v.string[0] != '-' && v.string[0] != '.') {
      static const std::pair<const char *, std::array<float, 3>> names[] = {
          {"black", {0, 0, 0}}, {"white", {1, 1, 1}}, {"gray", {0.5f, 0.5f, 0.5f}}, {"grey", {0.5f, 0.5f, 0.5f}},
          {"blue", {0, 0, 1}},  {"green", {0, 1, 0}}, {"red", {1, 0, 0}}};
      for (const auto &n : names)
        if (_stricmp(n.first, v.string.c_str()) == 0) {
          std::memcpy(out, n.second.data(), 3 * sizeof(float));
          return true;
        }
      return false;
    }
    if (!floats(v, c, 3))
      return false;
    const bool bytes = c[0] > 1 || c[1] > 1 || c[2] > 1;
    for (int i = 0; i < 3; ++i)
      out[i] = std::clamp(bytes ? c[i] / 255 : c[i], 0.0f, 1.0f);
    return true;
  }

  void water(const json::Value &o, const Transform &xf, const std::string &cls) {
    Water w;
    w.kind = cls == "WaterPlane" ? Water::Kind::Plane : cls == "WaterBlock" ? Water::Kind::Block : Water::Kind::River;
    w.name = o["name"].asString();
    w.transform = xf;
    if (w.kind == Water::Kind::Block) {
      // Torque's WaterBlock: its scale is the box's size (objectTransform
      // applied it); left out, 100 x 100 x 10.
      const float s[3] = {100, 100, 10};
      if (o["scale"].type == json::Value::Type::Null)
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 3; ++c)
            w.transform.m[r][c] *= s[c];
    }
    for (const auto &n : o["nodes"].array) {
      std::array<float, 8> node = {0, 0, 0, 10, 5, 0, 0, 1};
      for (size_t i = 0; i < 8 && i < n.size(); ++i)
        node[i] = float(n[i].asNumber(node[i]));
      w.nodes.push_back(node);
    }
    w.subdivideLength = std::max(0.5f, float(o["subdivideLength"].asNumber(3)));
    color(o["baseColor"], w.baseColor);
    w.hasUnderwaterColor = color(o["underwaterColor"], w.underwaterColor);
    w.fogDensity = float(o["waterFogDensity"].asNumber(0.1));
    w.fogDensityOffset = float(o["waterFogDensityOffset"].asNumber(1));
    w.depthGradientMax = float(o["depthGradientMax"].asNumber(50));
    w.depthGradientTex = o["depthGradientTex"].asString();
    if (!w.depthGradientTex.empty())
      w.depthGradientTex = vfs::FileSystem::resolve(level.dir, w.depthGradientTex);
    w.rippleTex = o["rippleTex"].asString("core/art/water/ripple.dds");
    w.rippleTex = vfs::FileSystem::resolve(level.dir, w.rippleTex);
    const auto &ripples = o["Ripples (texture animation)"];
    // Torque's defaults for layers that leave fields out.
    static const Water::Ripple defaults[3] = {{{7.14f, 7.14f}, {0, 1}, 0.065f, 1},
                                              {{6.25f, 12.5f}, {0.707f, 0.707f}, 0.09f, 1},
                                              {{50, 50}, {0.5f, 0.86f}, 0.04f, 0.3f}};
    for (int i = 0; i < 3; ++i) {
      Water::Ripple r = defaults[i];
      if (ripples.isArray() && size_t(i) < ripples.size()) {
        const auto &layer = ripples[size_t(i)];
        floats(layer["rippleTexScale"], r.scale, 2);
        floats(layer["rippleDir"], r.direction, 2);
        if (layer["rippleSpeed"].type == json::Value::Type::Number)
          r.speed = float(layer["rippleSpeed"].asNumber());
        if (layer["rippleMagnitude"].type == json::Value::Type::Number)
          r.magnitude = float(layer["rippleMagnitude"].asNumber());
      }
      w.ripples[i] = r;
    }
    w.rippleMagnitude = float(o["overallRippleMagnitude"].asNumber(1));
    const auto &waves = o["Waves (vertex undulation)"];
    static const Water::Wave waveDefaults[3] = {{{0, 1}, 1, 0.2f}, {{0.707f, 0.707f}, 1, 0.2f}, {{0.5f, 0.86f}, 1, 0.2f}};
    for (int i = 0; i < 3; ++i) {
      Water::Wave wave = waveDefaults[i];
      if (waves.isArray() && size_t(i) < waves.size()) {
        const auto &layer = waves[size_t(i)];
        floats(layer["waveDir"], wave.direction, 2);
        if (layer["waveSpeed"].type == json::Value::Type::Number)
          wave.speed = float(layer["waveSpeed"].asNumber());
        if (layer["waveMagnitude"].type == json::Value::Type::Number)
          wave.magnitude = float(layer["waveMagnitude"].asNumber());
      }
      w.waves[i] = wave;
    }
    w.waveMagnitude = float(o["overallWaveMagnitude"].asNumber(1));
    w.undulateMaxDist = float(o["undulateMaxDist"].asNumber(50));
    w.specularPower = float(o["specularPower"].asNumber(48));
    w.foamTex = o["foamTex"].asString("core/art/water/foam.dds");
    w.foamTex = vfs::FileSystem::resolve(level.dir, w.foamTex);
    w.foamTexLevel =
        vfs::FileSystem::resolve(level.dir, "./art/water/" + w.foamTex.substr(w.foamTex.find_last_of('/') + 1));
    const auto &foam = o["Foam"];
    float mostOpaque = -1;
    for (size_t i = 0; foam.isArray() && i < foam.size() && i < 2; ++i) {
      const auto &layer = foam[i];
      // Left out: Torque's 1; written as null: none.
      const auto &opacityField = layer["foamOpacity"];
      const bool written = std::any_of(layer.object.begin(), layer.object.end(),
                                       [](const auto &member) { return member.first == "foamOpacity"; });
      const float opacity = opacityField.isNumber() ? float(opacityField.asNumber()) : written ? 0.0f : 1.0f;
      float scale[2] = {1, 1};
      floats(layer["foamTexScale"], scale, 2);
      if (opacity > mostOpaque) {
        mostOpaque = opacity;
        w.foamScale = std::max(0.05f, scale[0]);
      }
    }
    w.foamMaxDepth = float(o["foamMaxDepth"].asNumber(2));
    w.foamOpacity = float(o["overallFoamOpacity"].asNumber(1));
    w.wetDepth = float(o["wetDepth"].asNumber(1.5));
    w.wetDarkening = float(o["wetDarkening"].asNumber(0.2));
    if (w.kind == Water::Kind::River && w.nodes.size() < 2)
      return;
    level.waters.push_back(std::move(w));
  }

  void prefab(const json::Value &o, const Transform &xf, int depth) {
    if (depth > 16)
      return;
    const std::string file = vfs::FileSystem::resolve(level.dir, o["filename"].asString());
    std::string text;
    std::vector<json::Value> objects;
    bool ok = !file.empty();
    if (ok && fs.readText(file, text)) {
      // .prefab.json: newline-delimited objects; .prefab: TorqueScript.
      const bool isJson = file.size() > 5 && file.compare(file.size() - 5, 5, ".json") == 0;
      ok = isJson ? json::parseStream(text, objects) : parseTorqueScript(text, objects);
    } else if (ok && fs.readText(file + ".json", text)) {
      ok = json::parseStream(text, objects);
    } else {
      ok = false;
    }
    if (!ok) {
      level.missingPrefabs.push_back(file);
      return;
    }
    for (const auto &child : objects)
      object(child, xf, depth + 1);
  }
};

// Torque's AngAxisF (degrees in mission files) as a row-major rotation.
void axisAngle(const float a[4], float r[3][3]) {
  float x = a[0], y = a[1], z = a[2];
  const float len = std::sqrt(x * x + y * y + z * z);
  if (len < 1e-8f) {
    x = 0;
    y = 0;
    z = 1;
  } else {
    x /= len;
    y /= len;
    z /= len;
  }
  const float t = a[3] * 3.14159265358979f / 180.0f;
  const float c = std::cos(t), s = std::sin(t), k = 1 - c;
  r[0][0] = c + x * x * k;
  r[0][1] = x * y * k - z * s;
  r[0][2] = x * z * k + y * s;
  r[1][0] = y * x * k + z * s;
  r[1][1] = c + y * y * k;
  r[1][2] = y * z * k - x * s;
  r[2][0] = z * x * k - y * s;
  r[2][1] = z * y * k + x * s;
  r[2][2] = c + z * z * k;
}

} // namespace

Transform Transform::compose(const Transform &a, const Transform &b) {
  Transform r;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 4; ++j) {
      float v = j == 3 ? a.m[i][3] : 0;
      for (int k = 0; k < 3; ++k)
        v += a.m[i][k] * b.m[k][j];
      r.m[i][j] = v;
    }
  }
  return r;
}

void Transform::apply(const float in[3], float out[3]) const {
  for (int i = 0; i < 3; ++i)
    out[i] = m[i][0] * in[0] + m[i][1] * in[1] + m[i][2] * in[2] + m[i][3];
}

void Transform::applyDir(const float in[3], float out[3]) const {
  for (int i = 0; i < 3; ++i)
    out[i] = m[i][0] * in[0] + m[i][1] * in[1] + m[i][2] * in[2];
}

Transform objectTransform(const json::Value &o) {
  Transform t;
  float r[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  float rm[9];
  float aa[4];
  if (floats(o["rotationMatrix"], rm, 9)) {
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j)
        r[i][j] = rm[i * 3 + j];
  } else if (floats(o["rotation"], aa, 4)) {
    axisAngle(aa, r);
  }
  float s[3] = {1, 1, 1};
  const json::Value &scale = o["scale"];
  if (!floats(scale, s, 3) && scale.isNumber())
    s[0] = s[1] = s[2] = float(scale.number);
  float p[3] = {};
  floats(o["position"], p, 3);
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j)
      t.m[i][j] = r[i][j] * s[j];
    t.m[i][3] = p[i];
  }
  return t;
}

namespace {
struct TorqueParser {
  const char *p, *end;
  void skip() {
    for (;;) {
      while (p < end && std::isspace(static_cast<unsigned char>(*p)))
        ++p;
      if (p + 1 < end && p[0] == '/' && p[1] == '/') {
        while (p < end && *p != '\n')
          ++p;
        continue;
      }
      return;
    }
  }
  bool atNew() const { return end - p > 4 && std::strncmp(p, "new", 3) == 0 && std::isspace(static_cast<unsigned char>(p[3])); }
  std::string ident() {
    std::string s;
    while (p < end && (std::isalnum(static_cast<unsigned char>(*p)) || std::strchr("_$[].", *p)))
      s += *p++;
    return s;
  }
  static json::Value str(std::string s) {
    json::Value v;
    v.type = json::Value::Type::String;
    v.string = std::move(s);
    return v;
  }
  // After "new": Class(name) { fields; children } ;
  bool object(json::Value &obj, int depth) {
    if (depth > 64)
      return false;
    p += 3;
    obj.type = json::Value::Type::Object;
    skip();
    obj.object.emplace_back("class", str(ident()));
    skip();
    if (p < end && *p == '(') {
      ++p;
      std::string name;
      while (p < end && *p != ')')
        name += *p++;
      if (p < end)
        ++p;
      if (!name.empty())
        obj.object.emplace_back("name", str(name));
    }
    skip();
    if (p >= end || *p != '{') {
      if (p < end && *p == ';')
        ++p;
      return true;
    }
    ++p;
    json::Value children;
    children.type = json::Value::Type::Array;
    for (;;) {
      skip();
      if (p >= end)
        return false;
      if (*p == '}') {
        ++p;
        skip();
        if (p < end && *p == ';')
          ++p;
        break;
      }
      if (atNew()) {
        children.array.emplace_back();
        if (!object(children.array.back(), depth + 1))
          return false;
        continue;
      }
      std::string key = ident();
      if (key.empty()) {
        ++p;
        continue;
      }
      skip();
      if (p >= end || *p != '=')
        continue;
      ++p;
      skip();
      std::string value;
      if (p < end && *p == '"') {
        ++p;
        while (p < end && *p != '"') {
          if (*p == '\\' && p + 1 < end)
            ++p;
          value += *p++;
        }
        if (p < end)
          ++p;
      } else {
        while (p < end && *p != ';' && *p != '}')
          value += *p++;
      }
      skip();
      if (p < end && *p == ';')
        ++p;
      obj.object.emplace_back(std::move(key), str(std::move(value)));
    }
    if (!children.array.empty())
      obj.object.emplace_back("__children", std::move(children));
    return true;
  }
};
} // namespace

bool parseTorqueScript(const std::string &text, std::vector<json::Value> &out) {
  TorqueParser t{text.c_str(), text.c_str() + text.size()};
  for (;;) {
    t.skip();
    if (t.p >= t.end)
      return true;
    if (t.atNew()) {
      out.emplace_back();
      if (!t.object(out.back(), 0))
        return false;
      continue;
    }
    // Statements before "new" ("$ThisPrefab = ").
    ++t.p;
    while (t.p < t.end && !t.atNew() && *t.p != '\n')
      ++t.p;
  }
}

bool loadLevel(const vfs::FileSystem &fs, const std::string &levelDir, Level &out, std::string *error) {
  out = Level{};
  std::string dir = levelDir;
  if (dir.find('/') == std::string::npos)
    dir = "/levels/" + dir;
  dir = vfs::FileSystem::key(dir) + "/";
  out.dir = dir;
  {
    std::string trimmed = dir.substr(0, dir.size() - 1);
    out.name = trimmed.substr(trimmed.find_last_of('/') + 1);
  }
  const auto files = fs.list(dir + "main/", "items.level.json");
  if (files.empty()) {
    if (error)
      *error = "no " + dir + "main/**/items.level.json";
    return false;
  }
  // Every object, and the groups' visibility by name (__parent chain).
  std::vector<json::Value> objects;
  for (const auto &file : files) {
    std::string text;
    if (!fs.readText(file, text))
      continue;
    std::string err;
    if (!json::parseStream(text, objects, &err) && error)
      *error += file + ": " + err + "\n";
  }
  std::unordered_map<std::string, const json::Value *> groups;
  for (const auto &o : objects) {
    const std::string cls = o["class"].asString();
    if (cls == "SimGroup")
      groups[o["name"].asString()] = &o;
  }
  auto groupHidden = [&](const json::Value &o) {
    std::string parent = o["__parent"].asString();
    for (int guard = 0; guard < 64 && !parent.empty(); ++guard) {
      const auto it = groups.find(parent);
      if (it == groups.end())
        return false;
      if (hiddenObject(*it->second))
        return true;
      parent = (*it->second)["__parent"].asString();
    }
    return false;
  };
  Builder builder{fs, out, {}};
  for (const auto &o : objects) {
    if (groupHidden(o)) {
      ++out.skippedHidden;
      continue;
    }
    builder.object(o, Transform{}, 0);
  }
  for (const auto &kv : builder.counts)
    out.classCounts.emplace_back(kv.first, kv.second);
  return true;
}

} // namespace beampt::scene
