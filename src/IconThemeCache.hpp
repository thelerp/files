#pragma once

#include "lerp/kit/Components.hpp"
#include "lerp/kit/LerpKit.hpp"

#include <QDir>
#include <QImage>
#include <QString>
#include <QStringList>

namespace lerp::files {

// Thin folder/MIME candidate mapper backed by LerpKit's unified FreeDesktop IconThemeEngine.
class IconThemeCache final {
public:
  static IconThemeCache& instance() {
    static IconThemeCache s;
    return s;
  }

  QImage iconFor(bool isDir, const QString& path, const QString& mimeIcon, const QString& genericIcon, int dim = 48) {
    QStringList candidates;
    if (isDir) {
      const QString home = QDir::homePath();
      if (path == home) candidates << QStringLiteral("user-home");
      else if (path == home + QStringLiteral("/Desktop")) candidates << QStringLiteral("user-desktop");
      else if (path == home + QStringLiteral("/Documents")) candidates << QStringLiteral("folder-documents");
      else if (path == home + QStringLiteral("/Downloads")) candidates << QStringLiteral("folder-download");
      else if (path == home + QStringLiteral("/Music")) candidates << QStringLiteral("folder-music");
      else if (path == home + QStringLiteral("/Pictures")) candidates << QStringLiteral("folder-pictures");
      else if (path == home + QStringLiteral("/Videos")) candidates << QStringLiteral("folder-videos");
      else if (path == home + QStringLiteral("/Public")) candidates << QStringLiteral("folder-publicshare");
      else if (path == home + QStringLiteral("/Templates")) candidates << QStringLiteral("folder-templates");
      candidates << QStringLiteral("folder") << QStringLiteral("inode-directory");
    } else {
      if (!mimeIcon.isEmpty()) candidates << mimeIcon;
      if (!genericIcon.isEmpty() && genericIcon != mimeIcon) candidates << genericIcon;
      candidates << QStringLiteral("text-x-generic") << QStringLiteral("application-octet-stream");
    }
    return lerp::kit::renderThemeColorIcon(candidates, dim);
  }

  void reloadIfThemeChanged() {
    lerp::kit::invalidateIconThemeCache();
  }
};

} // namespace lerp::files
