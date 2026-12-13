#include "level/vfs.h"
#include "level/json.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "level/inflate.h"

namespace fs = std::filesystem;

namespace beampt::vfs {

struct FileSystem::Archive {
  std::string path;
  FILE *file = nullptr;
  mutable std::mutex lock;
  ~Archive() {
    if (file)
      std::fclose(file);
  }
};

namespace {

uint16_t u16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t u32(const uint8_t *p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint64_t u64(const uint8_t *p) { return uint64_t(u32(p)) | (uint64_t(u32(p + 4)) << 32); }

bool seekRead(FILE *f, uint64_t offset, void *dst, size_t n) {
  if (_fseeki64(f, int64_t(offset), SEEK_SET) != 0)
    return false;
  return std::fread(dst, 1, n, f) == n;
}

FILE *openUtf8(const std::string &path) {
  return _wfopen(fs::u8path(path).wstring().c_str(), L"rb");
}

} // namespace

FileSystem::FileSystem() = default;
FileSystem::~FileSystem() = default;

std::string FileSystem::key(std::string_view path) {
  std::vector<std::string> parts;
  std::string cur;
  auto flush = [&] {
    if (cur.empty() || cur == ".") {
    } else if (cur == "..") {
      if (!parts.empty())
        parts.pop_back();
    } else {
      parts.push_back(cur);
    }
    cur.clear();
  };
  for (char c : path) {
    if (c == '\\' || c == '/')
      flush();
    else
      cur += char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  }
  flush();
  std::string out;
  for (const auto &p : parts) {
    out += '/';
    out += p;
  }
  return out.empty() ? "/" : out;
}

std::string FileSystem::directory(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string_view::npos ? std::string("/") : std::string(path.substr(0, slash + 1));
}

std::string FileSystem::resolve(std::string_view dir, std::string_view path) {
  if (path.empty())
    return {};
  if (path[0] == '/' || path[0] == '\\')
    return key(path);
  // BeamNG also writes root-relative paths without a leading slash
  // ("art/skies/..."), and level-relative ones ("./foo.dds"). A path that
  // starts with a known root folder is root-relative.
  static const char *roots[] = {"levels/", "assets/", "art/", "core/", "vehicles/", "shaders/"};
  for (const char *r : roots)
    if (path.size() > std::strlen(r) && _strnicmp(path.data(), r, std::strlen(r)) == 0)
      return key(path);
  std::string joined(dir);
  joined += '/';
  joined += path;
  return key(joined);
}

bool FileSystem::mountZip(const std::string &zipPath) {
  auto archive = std::make_unique<Archive>();
  archive->path = zipPath;
  archive->file = openUtf8(zipPath);
  if (!archive->file)
    return false;
  FILE *f = archive->file;
  _fseeki64(f, 0, SEEK_END);
  const uint64_t fileSize = uint64_t(_ftelli64(f));
  if (fileSize < 22)
    return false;
  // End of central directory: in the last 64 KiB + 22 bytes.
  const uint64_t tail = std::min<uint64_t>(fileSize, 65557);
  std::vector<uint8_t> buf(static_cast<size_t>(tail));
  if (!seekRead(f, fileSize - tail, buf.data(), buf.size()))
    return false;
  int64_t eocd = -1;
  for (int64_t i = int64_t(buf.size()) - 22; i >= 0; --i)
    if (u32(&buf[size_t(i)]) == 0x06054b50) {
      eocd = i;
      break;
    }
  if (eocd < 0)
    return false;
  const uint8_t *e = &buf[size_t(eocd)];
  uint64_t entries = u16(e + 10), cdSize = u32(e + 12), cdOffset = u32(e + 16);
  // Zip64 locator just before the EOCD.
  if ((entries == 0xFFFF || cdOffset == 0xFFFFFFFFu) && eocd >= 20 && u32(e - 20) == 0x07064b50) {
    const uint64_t z64 = u64(e - 20 + 8);
    uint8_t rec[56];
    if (seekRead(f, z64, rec, sizeof(rec)) && u32(rec) == 0x06064b50) {
      entries = u64(rec + 32);
      cdSize = u64(rec + 40);
      cdOffset = u64(rec + 48);
    }
  }
  std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
  if (!seekRead(f, cdOffset, cd.data(), cd.size()))
    return false;
  const uint32_t archiveIndex = uint32_t(m_archives.size());
  size_t pos = 0;
  for (uint64_t n = 0; n < entries && pos + 46 <= cd.size(); ++n) {
    const uint8_t *h = &cd[pos];
    if (u32(h) != 0x02014b50)
      break;
    Entry entry;
    entry.archive = archiveIndex;
    entry.method = u16(h + 10);
    entry.compressedSize = u32(h + 20);
    entry.size = u32(h + 24);
    const uint16_t nameLen = u16(h + 28), extraLen = u16(h + 30), commentLen = u16(h + 32);
    entry.localHeader = u32(h + 42);
    if (pos + 46 + nameLen + extraLen > cd.size())
      break;
    std::string_view name(reinterpret_cast<const char *>(h + 46), nameLen);
    // Zip64 extended information.
    const uint8_t *x = h + 46 + nameLen, *xEnd = x + extraLen;
    while (x + 4 <= xEnd) {
      const uint16_t id = u16(x), len = u16(x + 2);
      if (id == 1) {
        const uint8_t *v = x + 4;
        if (entry.size == 0xFFFFFFFFu && v + 8 <= x + 4 + len) {
          entry.size = u64(v);
          v += 8;
        }
        if (entry.compressedSize == 0xFFFFFFFFu && v + 8 <= x + 4 + len) {
          entry.compressedSize = u64(v);
          v += 8;
        }
        if (entry.localHeader == 0xFFFFFFFFu && v + 8 <= x + 4 + len)
          entry.localHeader = u64(v);
      }
      x += 4 + len;
    }
    pos += 46 + nameLen + extraLen + commentLen;
    if (name.empty() || name.back() == '/')
      continue;
    m_index[key(name)] = std::move(entry);
  }
  m_archives.push_back(std::move(archive));
  return true;
}

void FileSystem::mountLoose(const std::string &dir) {
  std::error_code ec;
  if (fs::is_directory(fs::u8path(dir), ec))
    m_looseRoots.push_back(dir);
}

bool FileSystem::mountInstall(const std::string &installDir) {
  std::error_code ec;
  const fs::path root = fs::u8path(installDir);
  if (!fs::is_directory(root / "content", ec))
    return false;
  std::vector<fs::path> zips;
  if (fs::exists(root / "gameengine.zip", ec))
    zips.push_back(root / "gameengine.zip");
  for (auto it = fs::recursive_directory_iterator(root / "content", ec); it != fs::recursive_directory_iterator();
       it.increment(ec)) {
    if (ec)
      break;
    if (it->is_regular_file(ec) && _wcsicmp(it->path().extension().c_str(), L".zip") == 0)
      zips.push_back(it->path());
  }
  // Deterministic order: sorted, gameengine first.
  std::sort(zips.begin() + (zips.empty() ? 0 : 1), zips.end());
  for (const auto &z : zips)
    mountZip(z.u8string());
  mountLoose(installDir);
  return true;
}

bool FileSystem::readEntry(const Entry &e, std::vector<uint8_t> &out) const {
  if (e.archive == UINT32_MAX) {
    FILE *f = openUtf8(e.loosePath);
    if (!f)
      return false;
    _fseeki64(f, 0, SEEK_END);
    out.resize(size_t(_ftelli64(f)));
    const bool ok = seekRead(f, 0, out.data(), out.size());
    std::fclose(f);
    return ok;
  }
  const Archive &a = *m_archives[e.archive];
  std::vector<uint8_t> raw;
  {
    std::lock_guard<std::mutex> guard(a.lock);
    uint8_t local[30];
    if (!seekRead(a.file, e.localHeader, local, sizeof(local)) || u32(local) != 0x04034b50)
      return false;
    const uint64_t data = e.localHeader + 30 + u16(local + 26) + u16(local + 28);
    raw.resize(size_t(e.compressedSize));
    if (!seekRead(a.file, data, raw.data(), raw.size()))
      return false;
  }
  if (e.method == 0) {
    out = std::move(raw);
    return true;
  }
  if (e.method == 8) {
    out.resize(size_t(e.size));
    return inflateRaw(raw.data(), raw.size(), out.data(), out.size());
  }
  return false; // other methods (lzma, zstd) are not used by BeamNG's zips
}

bool FileSystem::readRaw(std::string_view k, std::vector<uint8_t> &out) const {
  // Loose files first: BeamNG lets unpacked files override packed ones.
  for (auto it = m_looseRoots.rbegin(); it != m_looseRoots.rend(); ++it) {
    std::error_code ec;
    const fs::path p = fs::u8path(*it + std::string(k));
    if (fs::is_regular_file(p, ec)) {
      Entry e;
      e.loosePath = p.u8string();
      return readEntry(e, out);
    }
  }
  const auto found = m_index.find(std::string(k));
  return found != m_index.end() && readEntry(found->second, out);
}

bool FileSystem::exists(std::string_view path) const {
  const std::string k = key(path);
  if (m_index.count(k) || m_index.count(k + ".link"))
    return true;
  for (const auto &root : m_looseRoots) {
    std::error_code ec;
    if (fs::is_regular_file(fs::u8path(root + k), ec))
      return true;
  }
  return false;
}

bool FileSystem::read(std::string_view path, std::vector<uint8_t> &out) const {
  const std::string k = key(path);
  if (readRaw(k, out))
    return true;
  std::vector<uint8_t> link;
  if (!readRaw(k + ".link", link))
    return false;
  json::Value v;
  if (!json::parse(std::string_view(reinterpret_cast<const char *>(link.data()), link.size()), v))
    return false;
  const std::string target = v["path"].asString();
  return !target.empty() && readRaw(key(target), out);
}

bool FileSystem::readText(std::string_view path, std::string &out) const {
  std::vector<uint8_t> bytes;
  if (!read(path, bytes))
    return false;
  out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  return true;
}

std::vector<std::string> FileSystem::list(std::string_view dirPrefix, std::string_view suffix) const {
  std::string prefix = key(dirPrefix);
  if (prefix.back() != '/')
    prefix += '/';
  std::string lowSuffix = key(suffix).substr(1);
  if (!suffix.empty() && suffix[0] != '/' && lowSuffix.empty())
    lowSuffix = std::string(suffix);
  auto matches = [&](const std::string &k) {
    return k.compare(0, prefix.size(), prefix) == 0 &&
           (lowSuffix.empty() ||
            (k.size() >= lowSuffix.size() && k.compare(k.size() - lowSuffix.size(), lowSuffix.size(), lowSuffix) == 0));
  };
  std::vector<std::string> out;
  for (const auto &kv : m_index)
    if (matches(kv.first))
      out.push_back(kv.first);
  for (const auto &root : m_looseRoots) {
    std::error_code ec;
    const fs::path base = fs::u8path(root + prefix);
    if (!fs::is_directory(base, ec))
      continue;
    for (auto it = fs::recursive_directory_iterator(base, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (ec)
        break;
      if (!it->is_regular_file(ec))
        continue;
      const std::string k = key(prefix + fs::relative(it->path(), base, ec).u8string());
      if (matches(k))
        out.push_back(k);
    }
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

} // namespace beampt::vfs
