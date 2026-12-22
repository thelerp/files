#pragma once

#include <QString>

#include <functional>
#include <memory>
#include <vector>

namespace lerp::files {

struct FileManagerDbusRequest {
  enum class Kind { Folders, Items, ItemProperties };
  Kind kind = Kind::Folders;
  std::vector<QString> urisOrPaths; // native path when file://, otherwise raw URI
};

class FileManagerDbus final {
public:
  explicit FileManagerDbus(std::function<void(FileManagerDbusRequest)> onRequest);
  ~FileManagerDbus();
  FileManagerDbus(const FileManagerDbus&) = delete;
  FileManagerDbus& operator=(const FileManagerDbus&) = delete;

  void release();

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace lerp::files
