#pragma once

#include "FileTypes.h"
#include "VolumeHelpers.hpp"
#include "lerp/kit/Components.hpp"
#include "lerp/kit/LerpKit.hpp"

#include <QCollator>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lerp::files {

inline int naturalCompare(const QString& a, const QString& b) {
  thread_local QCollator col = []() {
    QCollator c;
    c.setNumericMode(true);
    c.setCaseSensitivity(Qt::CaseInsensitive);
    return c;
  }();
  return col.compare(a, b);
}

struct GridMetrics {
  qreal iconDim = 64.0;
  qreal cellW = 104.0;
  qreal cellH = 128.0;
  qreal textW = 96.0;
};

[[nodiscard]] inline GridMetrics gridMetricsForZoom(double zoom) noexcept {
  const qreal ic = std::lround(64.0 * zoom);
  const qreal cw = std::max<qreal>(104.0, ic + 40.0);
  const qreal ch = ic + 64.0;
  const qreal tw = std::max<qreal>(72.0, cw - lerp::kit::Tokens::Space::Sm);
  return {ic, cw, ch, tw};
}

[[nodiscard]] inline bool isThumbnailableFilename(const QString& name) {
  const int dot = name.lastIndexOf(QLatin1Char('.'));
  return dot > 0 && lerp::files::isThumbnailableSuffix(name.mid(dot + 1).toLower());
}

[[nodiscard]] inline QString formatFileSize(qint64 bytes) {
  return bytes < 0 ? QStringLiteral("—") : lerp::files::formatBytes(bytes);
}

[[nodiscard]] inline QString formatFileTimestamp(qint64 ms) {
  return ms <= 0 ? QStringLiteral("—") : lerp::files::formatModified(QDateTime::fromMSecsSinceEpoch(ms));
}

[[nodiscard]] inline std::optional<QString> completePathText(const QString& raw) {
  const bool tilde = raw.startsWith(QLatin1String("~/")) || raw == QLatin1String("~");
  const QString expanded = tilde ? (QDir::homePath() + raw.mid(1)) : raw;
  const int slash = expanded.lastIndexOf(QLatin1Char('/'));
  if (slash < 0) return std::nullopt;
  const QString parentDir = (slash == 0) ? QStringLiteral("/") : expanded.left(slash);
  const QString prefix = expanded.mid(slash + 1);
  const QDir dir(parentDir);
  if (!dir.exists()) return std::nullopt;
  QDir::Filters flt = QDir::Dirs | QDir::NoDotAndDotDot;
  if (prefix.startsWith(QLatin1Char('.'))) flt |= QDir::Hidden;
  QStringList matches;
  for (const QString& name : dir.entryList(flt, QDir::Name)) {
    if (name.startsWith(prefix, Qt::CaseInsensitive)) matches.append(name);
  }
  if (matches.isEmpty()) return std::nullopt;
  QString common = matches.first();
  for (int i = 1; i < matches.size(); ++i) {
    int j = 0;
    const int lim = std::min(common.size(), matches[i].size());
    while (j < lim && common[j].toLower() == matches[i][j].toLower()) ++j;
    common = common.left(j);
  }
  QString completed =
      (parentDir == QLatin1String("/") ? QStringLiteral("/") : (parentDir + QLatin1Char('/'))) + common;
  if (matches.size() == 1) completed += QLatin1Char('/');
  if (tilde && completed.startsWith(QDir::homePath())) {
    completed = QLatin1Char('~') + completed.mid(QDir::homePath().size());
  }
  return completed;
}

[[nodiscard]] inline const DriveInfo* findEnclosingMount(const QString& dir,
                                                         const std::vector<DriveInfo>& drives) {
  if (dir.isEmpty()) return nullptr;
  const QString clean = QDir::cleanPath(dir);
  const DriveInfo* best = nullptr;
  qsizetype bestLen = 0;
  for (const auto& d : drives) {
    if (!d.mounted || d.mountPath.empty()) continue;
    const QString mp = QDir::cleanPath(QString::fromStdString(d.mountPath));
    if (mp.isEmpty() || mp == QLatin1String("/")) continue;
    if ((clean == mp || clean.startsWith(mp + QLatin1Char('/'))) && mp.size() > bestLen) {
      best = &d;
      bestLen = mp.size();
    }
  }
  return best;
}

struct PathCrumb {
  QString label;
  QString path;
  lerp::kit::IconId icon = lerp::kit::IconId::None;
};

[[nodiscard]] inline std::vector<PathCrumb> buildPathBreadcrumbs(const QString& dir,
                                                                 const std::vector<DriveInfo>& drives) {
  std::vector<PathCrumb> crumbs;
  const QString cleanDir = QDir::cleanPath(dir);
  const QString home = QDir::homePath();

  if (const auto* drv = findEnclosingMount(cleanDir, drives)) {
    const QString mp = QDir::cleanPath(QString::fromStdString(drv->mountPath));
    const QString volName = QString::fromStdString(drv->name);
    const lerp::kit::IconId drvIcon = drv->removable ? lerp::kit::IconId::HardDrive : lerp::kit::IconId::Database;
    crumbs.push_back({volName.isEmpty() ? lerp::files::formatFolderTitle(mp) : volName, mp, drvIcon});
    const QString rel = cleanDir.mid(mp.size()).trimmed();
    QString acc = mp;
    for (const QString& part : rel.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
      acc += QLatin1Char('/') + part;
      crumbs.push_back({part, acc, lerp::kit::IconId::None});
    }
  } else if (cleanDir == home || cleanDir.startsWith(home + QLatin1Char('/'))) {
    crumbs.push_back({QStringLiteral("Home"), home, lerp::kit::IconId::None});
    const QString rel = cleanDir.mid(home.size()).trimmed();
    QString acc = home;
    for (const QString& part : rel.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
      acc += QLatin1Char('/') + part;
      crumbs.push_back({part, acc, lerp::kit::IconId::None});
    }
  } else {
    crumbs.push_back({QStringLiteral("File System"), QStringLiteral("/"), lerp::kit::IconId::Database});
    QString acc;
    for (const QString& part : cleanDir.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
      acc += QLatin1Char('/') + part;
      crumbs.push_back({part, acc, lerp::kit::IconId::None});
    }
  }
  return crumbs;
}

template <typename Owner, typename GetWindow>
[[nodiscard]] VolumeOpCallbacks makeVolumeOpCallbacks(
    const std::shared_ptr<lerp::kit::UiDispatcher<Owner>>& disp,
    GetWindow getWindow) {
  VolumeOpCallbacks cbs;
  cbs.askPassword = [disp, getWindow](const std::string& message,
                                      std::function<void(bool, const std::string&)> reply) {
    if (!disp || !disp->alive.load(std::memory_order_acquire) || !disp->owner) {
      reply(false, {});
      return;
    }
    lerp::kit::Window* win = getWindow(disp->owner.data());
    if (!win) {
      reply(false, {});
      return;
    }
    auto replied = std::make_shared<bool>(false);
    lerp::kit::InputDialogSpec spec;
    spec.title = QStringLiteral("Unlock Device");
    spec.placeholder = QString::fromStdString(message);
    spec.confirmLabel = QStringLiteral("Unlock");
    spec.passwordMode = true;
    spec.width = 380.0;
    spec.onAccept = [reply, replied](const QString& pw) {
      if (!*replied) {
        *replied = true;
        reply(true, pw.toStdString());
      }
    };
    spec.onCancel = [reply, replied]() {
      if (!*replied) {
        *replied = true;
        reply(false, {});
      }
    };
    lerp::kit::showInputDialog(win, spec);
  };
  cbs.onUnmountProgress = [disp, getWindow](const std::string& msg) {
    if (!disp || !disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    if (lerp::kit::Window* win = getWindow(disp->owner.data())) {
      win->showToast(QString::fromStdString(msg), lerp::kit::ToastTone::Warning, 6000);
    }
  };
  cbs.onBusyProcesses = [disp, getWindow](const std::string& summary, const std::vector<std::string>&) {
    if (!disp || !disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    if (lerp::kit::Window* win = getWindow(disp->owner.data())) {
      win->showToast(QString::fromStdString(summary), lerp::kit::ToastTone::Danger, 4800);
    }
  };
  return cbs;
}

} // namespace lerp::files
