#include "level/shape.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>

#include "pugixml.hpp"

namespace beampt::shape {
namespace {

using Mat = float[4][4]; // row-major, column vectors

void identity(float m[4][4]) {
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      m[i][j] = i == j ? 1.0f : 0.0f;
}

void multiply(const float a[4][4], const float b[4][4], float out[4][4]) {
  float r[4][4];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      float v = 0;
      for (int k = 0; k < 4; ++k)
        v += a[i][k] * b[k][j];
      r[i][j] = v;
    }
  std::memcpy(out, r, sizeof(r));
}

std::vector<float> parseFloats(const char *s) {
  std::vector<float> out;
  while (*s) {
    char *stop = nullptr;
    const float v = std::strtof(s, &stop);
    if (stop == s) {
      ++s;
      continue;
    }
    out.push_back(v);
    s = stop;
  }
  return out;
}

std::vector<int> parseInts(const char *s) {
  std::vector<int> out;
  while (*s) {
    char *stop = nullptr;
    const long v = std::strtol(s, &stop, 10);
    if (stop == s) {
      ++s;
      continue;
    }
    out.push_back(int(v));
    s = stop;
  }
  return out;
}

std::string lower(std::string s) {
  for (char &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A node's local transform from <matrix>, <translate>, <rotate>, <scale>, in order.
void nodeTransform(const pugi::xml_node &node, float out[4][4]) {
  identity(out);
  for (pugi::xml_node c = node.first_child(); c; c = c.next_sibling()) {
    const char *name = c.name();
    float t[4][4];
    identity(t);
    const auto v = parseFloats(c.child_value());
    if (!std::strcmp(name, "matrix") && v.size() >= 16) {
      for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
          t[i][j] = v[size_t(i * 4 + j)];
    } else if (!std::strcmp(name, "translate") && v.size() >= 3) {
      t[0][3] = v[0];
      t[1][3] = v[1];
      t[2][3] = v[2];
    } else if (!std::strcmp(name, "scale") && v.size() >= 3) {
      t[0][0] = v[0];
      t[1][1] = v[1];
      t[2][2] = v[2];
    } else if (!std::strcmp(name, "rotate") && v.size() >= 4) {
      float x = v[0], y = v[1], z = v[2];
      const float len = std::sqrt(x * x + y * y + z * z);
      if (len > 0) {
        x /= len;
        y /= len;
        z /= len;
      }
      const float a = v[3] * 3.14159265358979f / 180.0f, cs = std::cos(a), sn = std::sin(a), k = 1 - cs;
      t[0][0] = cs + x * x * k;
      t[0][1] = x * y * k - z * sn;
      t[0][2] = x * z * k + y * sn;
      t[1][0] = y * x * k + z * sn;
      t[1][1] = cs + y * y * k;
      t[1][2] = y * z * k - x * sn;
      t[2][0] = z * x * k - y * sn;
      t[2][1] = z * y * k + x * sn;
      t[2][2] = cs + z * z * k;
    } else {
      continue;
    }
    multiply(out, t, out);
  }
}

struct Source {
  std::vector<float> data;
  int stride = 1;
};

struct Reader {
  pugi::xml_document doc;
  std::unordered_map<std::string, pugi::xml_node> ids;
  std::unordered_map<std::string, Source> sources;
  bool yUp = false;
  float unit = 1;

  pugi::xml_node byUrl(const char *url) {
    if (!url || url[0] != '#')
      return {};
    const auto it = ids.find(url + 1);
    return it == ids.end() ? pugi::xml_node{} : it->second;
  }

  const Source *source(const char *url) {
    if (!url || url[0] != '#')
      return nullptr;
    const std::string id = url + 1;
    if (auto it = sources.find(id); it != sources.end())
      return &it->second;
    pugi::xml_node node = byUrl(url);
    if (!node)
      return nullptr;
    Source s;
    s.data = parseFloats(node.child("float_array").child_value());
    s.stride = std::max(1, node.child("technique_common").child("accessor").attribute("stride").as_int(1));
    return &(sources[id] = std::move(s));
  }

  void index(pugi::xml_node n) {
    for (pugi::xml_node c = n.first_child(); c; c = c.next_sibling()) {
      if (const char *id = c.attribute("id").value(); id && *id)
        ids.emplace(id, c);
      index(c);
    }
  }
};

struct Pending {
  std::string object, name;
  int size = 0;
  float transform[4][4];
  pugi::xml_node geometry;
  std::map<std::string, std::string> materials; // symbol -> material name
};

bool skipName(const std::string &lowName) {
  static const char *prefixes[] = {"colmesh", "collision", "los", "bounds", "bb::", "bb_", "nulldetail", "autobillboard",
                                   "imposter"};
  for (const char *p : prefixes)
    if (lowName.compare(0, std::strlen(p), p) == 0)
      return true;
  return false;
}

void collect(Reader &r, pugi::xml_node node, const float parent[4][4], std::vector<Pending> &out, Shape &shape) {
  float local[4][4], world[4][4];
  nodeTransform(node, local);
  multiply(parent, local, world);
  // Nodes may be instanced (<instance_node>).
  for (pugi::xml_node in = node.child("instance_node"); in; in = in.next_sibling("instance_node"))
    if (pugi::xml_node target = r.byUrl(in.attribute("url").value()))
      collect(r, target, world, out, shape);
  // An unnamed node (exporters put the geometry in one under the named
  // object node) takes its nearest named ancestor's name: the detail size
  // and collision naming are on that one.
  std::string name;
  for (pugi::xml_node n = node; n && n.name() == std::string("node") && name.empty(); n = n.parent())
    name = n.attribute("name") ? n.attribute("name").value() : n.attribute("id").value();
  for (pugi::xml_node ig = node.child("instance_geometry"); ig; ig = ig.next_sibling("instance_geometry")) {
    Pending p;
    p.name = name;
    if (skipName(lower(name))) {
      ++shape.droppedCollision;
      continue;
    }
    if (!detailSize(name, p.object, p.size)) {
      p.object = name;
      p.size = INT32_MAX; // unnumbered: always drawn
    }
    if (p.size < 0) {
      ++shape.droppedCollision;
      continue;
    }
    std::memcpy(p.transform, world, sizeof(world));
    p.geometry = r.byUrl(ig.attribute("url").value());
    for (pugi::xml_node im : ig.child("bind_material").child("technique_common").children("instance_material")) {
      std::string material = im.attribute("target").value();
      if (pugi::xml_node m = r.byUrl(material.c_str()); m && m.attribute("name"))
        material = m.attribute("name").value();
      else if (!material.empty() && material[0] == '#')
        material = material.substr(1);
      p.materials[im.attribute("symbol").value()] = material;
    }
    if (p.geometry)
      out.push_back(std::move(p));
  }
  for (pugi::xml_node c = node.child("node"); c; c = c.next_sibling("node"))
    collect(r, c, world, out, shape);
}

void transformPoint(const float m[4][4], const float in[3], float out[3]) {
  for (int i = 0; i < 3; ++i)
    out[i] = m[i][0] * in[0] + m[i][1] * in[1] + m[i][2] * in[2] + m[i][3];
}

// Builds triangles for one primitive element (<triangles>/<polylist>/<polygons>).
void primitive(Reader &r, const Pending &p, pugi::xml_node prim, pugi::xml_node meshNode, const float normalM[3][3],
               std::map<std::string, mesh::Surface> &bySurface, Shape &shape) {
  struct Input {
    const Source *source = nullptr;
    int offset = 0;
  };
  Input position, normal, uv, color;
  int stride = 0;
  for (pugi::xml_node in : prim.children("input")) {
    const std::string semantic = in.attribute("semantic").value();
    const int offset = in.attribute("offset").as_int();
    stride = std::max(stride, offset + 1);
    if (semantic == "VERTEX") {
      // <vertices> holds POSITION (and sometimes NORMAL/TEXCOORD).
      pugi::xml_node verts = r.byUrl(in.attribute("source").value());
      for (pugi::xml_node vi : verts.children("input")) {
        const std::string s = vi.attribute("semantic").value();
        Input x{r.source(vi.attribute("source").value()), offset};
        if (s == "POSITION")
          position = x;
        else if (s == "NORMAL")
          normal = x;
        else if (s == "TEXCOORD" && !uv.source)
          uv = x;
        else if (s == "COLOR")
          color = x;
      }
    } else if (semantic == "NORMAL") {
      normal = {r.source(in.attribute("source").value()), offset};
    } else if (semantic == "TEXCOORD") {
      if (!uv.source || in.attribute("set").as_int() == 0)
        if (in.attribute("set").as_int(0) == 0 || !uv.source)
          uv = {r.source(in.attribute("source").value()), offset};
    } else if (semantic == "COLOR") {
      color = {r.source(in.attribute("source").value()), offset};
    }
  }
  if (!position.source || stride == 0)
    return;
  const std::string symbol = prim.attribute("material").value();
  std::string material = symbol;
  if (auto it = p.materials.find(symbol); it != p.materials.end())
    material = it->second;
  mesh::Surface &surf = bySurface[p.object + "\x1f" + material];
  surf.material = material;

  // Polygon vertex counts: <vcount> for polylist, 3 for triangles, one <p> each for polygons.
  std::vector<int> indices, counts;
  const std::string kind = prim.name();
  if (kind == "polygons") {
    for (pugi::xml_node pe : prim.children("p")) {
      const auto list = parseInts(pe.child_value());
      counts.push_back(int(list.size()) / stride);
      indices.insert(indices.end(), list.begin(), list.end());
    }
  } else {
    indices = parseInts(prim.child("p").child_value());
    if (kind == "polylist")
      counts = parseInts(prim.child("vcount").child_value());
    else
      counts.assign(indices.size() / size_t(stride) / 3, 3);
  }
  auto fetch = [&](const Input &in, size_t corner, float *out, int n, float fallback) {
    for (int i = 0; i < n; ++i)
      out[i] = fallback;
    if (!in.source)
      return;
    const size_t at = corner * size_t(stride) + size_t(in.offset);
    if (at >= indices.size())
      return;
    const size_t base = size_t(indices[at]) * size_t(in.source->stride);
    for (int i = 0; i < n && i < in.source->stride; ++i)
      if (base + size_t(i) < in.source->data.size())
        out[i] = in.source->data[base + size_t(i)];
  };
  size_t corner = 0;
  for (int count : counts) {
    if (count < 3) {
      corner += size_t(std::max(count, 0));
      continue;
    }
    const uint32_t first = uint32_t(surf.vertices.size());
    for (int k = 0; k < count; ++k, ++corner) {
      mesh::Vertex v{};
      float pos[3], nrm[3], tc[2], col[4];
      fetch(position, corner, pos, 3, 0);
      fetch(normal, corner, nrm, 3, 0);
      fetch(uv, corner, tc, 2, 0);
      fetch(color, corner, col, 4, 1);
      transformPoint(p.transform, pos, v.position);
      for (int i = 0; i < 3; ++i)
        v.normal[i] = normalM[i][0] * nrm[0] + normalM[i][1] * nrm[1] + normalM[i][2] * nrm[2];
      const float len = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
      if (len > 1e-12f)
        for (float &c : v.normal)
          c /= len;
      if (r.yUp) {
        const float y = v.position[1];
        v.position[1] = -v.position[2];
        v.position[2] = y;
        const float ny = v.normal[1];
        v.normal[1] = -v.normal[2];
        v.normal[2] = ny;
      }
      for (float &c : v.position)
        c *= r.unit;
      v.uv[0] = tc[0];
      v.uv[1] = 1.0f - tc[1]; // COLLADA's V is up; textures are top-down
      auto byte = [](float f) { return uint32_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
      v.color = byte(col[0]) | (byte(col[1]) << 8) | (byte(col[2]) << 16) | (byte(col[3]) << 24);
      shape.bounds.add(v.position);
      surf.vertices.push_back(v);
    }
    for (int k = 1; k + 1 < count; ++k) {
      surf.indices.insert(surf.indices.end(), {first, first + uint32_t(k), first + uint32_t(k + 1)});
      ++shape.triangles;
    }
  }
  (void)meshNode;
}

} // namespace

bool detailSize(const std::string &name, std::string &object, int &size) {
  size_t end = name.size();
  size_t digits = end;
  while (digits > 0 && std::isdigit(static_cast<unsigned char>(name[digits - 1])))
    --digits;
  if (digits == end)
    return false;
  bool negative = digits > 0 && name[digits - 1] == '-';
  size = std::atoi(name.c_str() + digits);
  if (negative) {
    size = -size;
    --digits;
  }
  object = name.substr(0, digits);
  return true;
}

bool parseDae(const std::string &text, Shape &out, std::string *error) {
  out = Shape{};
  Reader r;
  const auto result = r.doc.load_buffer(text.data(), text.size(), pugi::parse_default, pugi::encoding_utf8);
  if (!result) {
    if (error)
      *error = result.description();
    return false;
  }
  pugi::xml_node root = r.doc.child("COLLADA");
  if (!root) {
    if (error)
      *error = "not COLLADA";
    return false;
  }
  r.index(root);
  const std::string up = root.child("asset").child_value("up_axis");
  r.yUp = up == "Y_UP";
  r.unit = root.child("asset").child("unit").attribute("meter").as_float(1);
  if (!(r.unit > 0))
    r.unit = 1;
  pugi::xml_node scene = r.byUrl(root.child("scene").child("instance_visual_scene").attribute("url").value());
  if (!scene)
    scene = root.child("library_visual_scenes").child("visual_scene");
  std::vector<Pending> pending;
  float id[4][4];
  identity(id);
  for (pugi::xml_node n = scene.child("node"); n; n = n.next_sibling("node"))
    collect(r, n, id, pending, out);
  // The detail levels: the shape's distinct detail sizes, largest first. At
  // a level of size S an object draws its mesh of the largest size up to S
  // (none when all of its sizes are larger: it is left out there, as Torque
  // drops a mesh that has no detail at that size); unnumbered meshes draw at
  // every level.
  std::vector<int> sizes;
  for (const auto &p : pending)
    if (p.size != INT32_MAX && std::find(sizes.begin(), sizes.end(), p.size) == sizes.end())
      sizes.push_back(p.size);
  std::sort(sizes.rbegin(), sizes.rend());
  if (sizes.empty())
    sizes.push_back(INT32_MAX);
  auto build = [&](int levelSize, Shape &target) {
    // Per object: the largest of its sizes up to levelSize.
    std::unordered_map<std::string, int> chosen;
    for (const auto &p : pending) {
      if (p.size > levelSize && p.size != INT32_MAX)
        continue;
      auto &c = chosen.try_emplace(p.object, p.size).first->second;
      c = std::max(c, p.size);
    }
    std::map<std::string, mesh::Surface> bySurface;
    for (const auto &p : pending) {
      const auto found = chosen.find(p.object);
      if (found == chosen.end() || p.size != found->second) {
        ++target.droppedLod;
        continue;
      }
      // Normals by the inverse transpose of the upper 3x3.
      const auto &m = p.transform;
      float c[3][3];
      c[0][0] = m[1][1] * m[2][2] - m[1][2] * m[2][1];
      c[0][1] = m[1][2] * m[2][0] - m[1][0] * m[2][2];
      c[0][2] = m[1][0] * m[2][1] - m[1][1] * m[2][0];
      c[1][0] = m[0][2] * m[2][1] - m[0][1] * m[2][2];
      c[1][1] = m[0][0] * m[2][2] - m[0][2] * m[2][0];
      c[1][2] = m[0][1] * m[2][0] - m[0][0] * m[2][1];
      c[2][0] = m[0][1] * m[1][2] - m[0][2] * m[1][1];
      c[2][1] = m[0][2] * m[1][0] - m[0][0] * m[1][2];
      c[2][2] = m[0][0] * m[1][1] - m[0][1] * m[1][0];
      // The cofactor matrix is the inverse transpose up to the determinant's scale.
      const float det = m[0][0] * c[0][0] + m[0][1] * c[0][1] + m[0][2] * c[0][2];
      const bool mirrored = det < 0;
      if (mirrored)
        for (auto &row : c)
          for (float &v : row)
            v = -v;
      pugi::xml_node meshNode = p.geometry.child("mesh");
      for (pugi::xml_node prim = meshNode.first_child(); prim; prim = prim.next_sibling()) {
        const std::string kind = prim.name();
        if (kind != "triangles" && kind != "polylist" && kind != "polygons")
          continue;
        std::string symbol = prim.attribute("material").value();
        std::string material = symbol;
        if (auto it = p.materials.find(symbol); it != p.materials.end())
          material = it->second;
        mesh::Surface &surf = bySurface[p.object + "\x1f" + material];
        const size_t firstIndex = surf.indices.size();
        primitive(r, p, prim, meshNode, c, bySurface, target);
        // A mirrored node transform flips the winding back.
        if (mirrored)
          for (size_t i = firstIndex; i + 2 < surf.indices.size(); i += 3)
            std::swap(surf.indices[i + 1], surf.indices[i + 2]);
      }
    }
    for (auto &kv : bySurface)
      if (!kv.second.indices.empty())
        target.surfaces.push_back(std::move(kv.second));
  };
  build(sizes[0], out);
  out.detailSize = sizes[0];
  for (size_t i = 1; i < sizes.size(); ++i) {
    Shape level;
    build(sizes[i], level);
    out.lower.push_back({sizes[i], std::move(level.surfaces), level.triangles});
  }
  return true;
}

bool load(const vfs::FileSystem &fs, const std::string &path, Shape &out, std::string *error) {
  std::string dae = vfs::FileSystem::key(path);
  if (dae.size() > 5 && dae.compare(dae.size() - 5, 5, ".cdae") == 0)
    dae.replace(dae.size() - 5, 5, ".dae");
  std::string text;
  if (!fs.readText(dae, text)) {
    if (error)
      *error = "missing " + dae;
    return false;
  }
  return parseDae(text, out, error);
}

} // namespace beampt::shape
