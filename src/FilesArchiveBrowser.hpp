#pragma once

#include "lerp/kit/LerpKit.hpp"

#include <QString>

#include <functional>
#include <string>
#include <vector>

namespace lerp::files {

struct ArchiveBrowserCallbacks {
  std::function<void(QString archivePath, QString destParent, std::vector<std::string> selected)> onExtract;
  std::function<void(QString localPath)> onOpenMember;
  std::function<void(QString msg, lerp::kit::ToastTone tone)> onToast;
};

void showArchiveBrowserSheet(lerp::kit::Window* win, const QString& archivePath, ArchiveBrowserCallbacks cb);

} // namespace lerp::files
