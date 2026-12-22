#pragma once

#include "lerp/kit/LerpKit.hpp"

#include <QString>

#include <functional>

namespace lerp::files {

struct DiskUsageCallbacks {
  std::function<void(QString folderPath)> onOpenFolder;
  std::function<void(QString path)> onTrashItem;
  std::function<void(QString msg, lerp::kit::ToastTone tone)> onToast;
};

void showDiskUsageSheet(lerp::kit::Window* win, const QString& rootPath, DiskUsageCallbacks cb);

} // namespace lerp::files
