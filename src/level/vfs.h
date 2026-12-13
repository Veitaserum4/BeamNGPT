#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// BeamNG's virtual file system, read only: every zip under the install's
// content/ (and gameengine.zip) plus loose files under the install root and the
// user folder. Zip entries are root-relative ("levels/smallgrid/...") and map
// to the virtual path "/levels/smallgrid/...". Paths compare case-insensitively.
// Later mounts override earlier ones (loose files override zips, as in BeamNG).
namespace beampt::vfs {

class FileSystem {
public:
  FileSystem();
  ~FileSystem();
  FileSystem(const FileSystem &) = delete;
  FileSystem &operator=(const FileSystem &) = delete;

  // Mounts the install's archives (content/**.zip, gameengine.zip) and its root
  // as loose files. False when the folder is not a BeamNG install.
  bool mountInstall(const std::string &installDir);
  // Mounts one zip (false: unreadable or not a zip).
  bool mountZip(const std::string &zipPath);
  // Mounts a directory whose contents map to "/".
  void mountLoose(const std::string &dir);

  // Normalises a path to the index key: lower case, forward slashes, leading
  // '/', '.' and '..' resolved.
  static std::string key(std::string_view path);
  // Resolves a path relative to a directory ("/levels/x/") as BeamNG does:
  // absolute ("/assets/...") stays, otherwise it is joined to `dir`.
  static std::string resolve(std::string_view dir, std::string_view path);
  static std::string directory(std::string_view path); // with a trailing '/'

  bool exists(std::string_view path) const;
  // Reads a file, following one level of ".link" redirect ({"path": ...}) when
  // the file itself is missing. False when missing.
  bool read(std::string_view path, std::vector<uint8_t> &out) const;
  bool readText(std::string_view path, std::string &out) const;
  // Every indexed file under a directory prefix (keys), optionally filtered by suffix.
  std::vector<std::string> list(std::string_view dirPrefix, std::string_view suffix = {}) const;

  size_t fileCount() const { return m_index.size(); }
  size_t archiveCount() const { return m_archives.size(); }

private:
  struct Archive;
  struct Entry {
    uint32_t archive = UINT32_MAX; // UINT32_MAX: loose file
    uint16_t method = 0;
    uint64_t localHeader = 0;
    uint64_t compressedSize = 0, size = 0;
    std::string loosePath; // loose files only
  };
  bool readEntry(const Entry &e, std::vector<uint8_t> &out) const;
  bool readRaw(std::string_view key, std::vector<uint8_t> &out) const;

  std::vector<std::unique_ptr<Archive>> m_archives;
  std::unordered_map<std::string, Entry> m_index;
  std::vector<std::string> m_looseRoots;
};

} // namespace beampt::vfs
