#include "level/scene.h"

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
