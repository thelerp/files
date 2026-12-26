#pragma once

#include "FileTypes.h"
#include "VolumeHelpers.hpp"
#include "fs/directory_session.h"
#include "lerp/kit/Components.hpp"
#include "lerp/kit/LerpKit.hpp"

#include <QCollator>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lerp::files {

inline const QCollator& threadLocalNaturalCollator() {
  thread_local QCollator col = []() {
    QCollator c;
    c.setNumericMode(true);
    c.setCaseSensitivity(Qt::CaseInsensitive);
    return c;
  }();
  return col;
}

inline int naturalCompare(const QString& a, const QString& b) {
  return threadLocalNaturalCollator().compare(a, b);
}

enum class EntrySortKey { Name, Type, Size, Modified };

// Thread-safe filter + sort producing indices into `entries`.
// Precomputes QCollatorSortKey in O(N) for string sorts and compares integer timestamps/sizes
// directly for O(N log N) numeric sorts without re-collating names.
[[nodiscard]] inline std::vector<int> computeFilteredSortedIndices(
    const QVector<lerp::files::FileEntry>& entries,
    const QString& filterQuery,
    EntrySortKey sortKey,
    bool sortAsc,
    bool foldersFirst,
    bool skipSort = false) {
  std::vector<int> filtered;
  filtered.reserve(static_cast<std::size_t>(entries.size()));

  const QStringList tokens = filterQuery.isEmpty()
      ? QStringList()
      : filterQuery.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);

  for (qsizetype i = 0; i < entries.size(); ++i) {
    if (!tokens.isEmpty()) {
      const QString& name = entries[i].name;
      bool allMatch = true;
      for (const QString& tok : tokens) {
        if (!name.contains(tok, Qt::CaseInsensitive)) {
          allMatch = false;
          break;
        }
      }
      if (!allMatch) continue;
    }
    filtered.push_back(static_cast<int>(i));
  }

  if (skipSort || filtered.size() <= 1) return filtered;

  const QCollator& col = threadLocalNaturalCollator();

  if (sortKey == EntrySortKey::Name) {
    std::vector<QCollatorSortKey> nameKeys;
    nameKeys.reserve(static_cast<std::size_t>(entries.size()));
    for (qsizetype i = 0; i < entries.size(); ++i) {
      nameKeys.push_back(col.sortKey(entries[i].name));
    }
    std::sort(filtered.begin(), filtered.end(), [&](int ia, int ib) {
      const auto& a = entries[ia];
      const auto& b = entries[ib];
      if (foldersFirst && a.isDir != b.isDir) return a.isDir;
      const int cmp = nameKeys[static_cast<std::size_t>(ia)].compare(nameKeys[static_cast<std::size_t>(ib)]);
      if (cmp == 0) return ia < ib;
      return sortAsc ? (cmp < 0) : (cmp > 0);
    });
  } else if (sortKey == EntrySortKey::Type) {
    std::unordered_map<QString, QCollatorSortKey> typeKeyCache;
    std::vector<const QCollatorSortKey*> typeKeys(static_cast<std::size_t>(entries.size()), nullptr);
    std::vector<QCollatorSortKey> nameKeys;
    nameKeys.reserve(static_cast<std::size_t>(entries.size()));
    for (qsizetype i = 0; i < entries.size(); ++i) {
      const auto& e = entries[i];
      nameKeys.push_back(col.sortKey(e.name));
      if (!e.isDir) {
        auto [it, inserted] = typeKeyCache.try_emplace(e.typeText, col.sortKey(e.typeText));
        typeKeys[static_cast<std::size_t>(i)] = &it->second;
      }
    }
    std::sort(filtered.begin(), filtered.end(), [&](int ia, int ib) {
      const auto& a = entries[ia];
      const auto& b = entries[ib];
      if (foldersFirst && a.isDir != b.isDir) return a.isDir;
      int cmp = 0;
      if (a.isDir != b.isDir) {
        cmp = a.isDir ? -1 : 1;
      } else if (!a.isDir) {
        const auto* ka = typeKeys[static_cast<std::size_t>(ia)];
        const auto* kb = typeKeys[static_cast<std::size_t>(ib)];
        if (ka && kb && ka != kb) cmp = ka->compare(*kb);
      }
      if (cmp == 0) {
        cmp = nameKeys[static_cast<std::size_t>(ia)].compare(nameKeys[static_cast<std::size_t>(ib)]);
      }
      if (cmp == 0) return ia < ib;
      return sortAsc ? (cmp < 0) : (cmp > 0);
    });
  } else {
    // Size / Modified: fast integer comparison; only collate names on exact ties.
    std::sort(filtered.begin(), filtered.end(), [&](int ia, int ib) {
      const auto& a = entries[ia];
      const auto& b = entries[ib];
      if (foldersFirst && a.isDir != b.isDir) return a.isDir;
      int cmp = 0;
      if (sortKey == EntrySortKey::Size) {
        cmp = (a.sizeBytes < b.sizeBytes) ? -1 : (a.sizeBytes > b.sizeBytes ? 1 : 0);
      } else {
        cmp = (a.modifiedMs < b.modifiedMs) ? -1 : (a.modifiedMs > b.modifiedMs ? 1 : 0);
      }
      if (cmp == 0) cmp = col.compare(a.name, b.name);
      if (cmp == 0) return ia < ib;
      return sortAsc ? (cmp < 0) : (cmp > 0);
    });
  }
  return filtered;
}

// Deduplicates in-flight thumbnail requests per view, coalesces viewport repaints to a single
// frame tick, and defers decoding files modified within the last 3s (e.g. active recordings).
class ThumbnailScheduler final {
public:
  static constexpr std::size_t kMaxPending = 48;
  static constexpr qint64 kCooloffMs = 3000;
  static constexpr int kRepaintCoalesceMs = 32;

  void init(QObject* owner, std::function<void()> onRefresh) {
    m_owner = owner;
    m_refreshTimer = new QTimer(owner);
    m_refreshTimer->setSingleShot(true);
    m_refreshTimer->setInterval(kRepaintCoalesceMs);
    QObject::connect(m_refreshTimer, &QTimer::timeout, owner, onRefresh);

    m_cooldownTimer = new QTimer(owner);
    m_cooldownTimer->setSingleShot(true);
    m_cooldownTimer->setInterval(static_cast<int>(kCooloffMs));
    QObject::connect(m_cooldownTimer, &QTimer::timeout, owner, std::move(onRefresh));
  }

  void reset() {
    ++m_generation;
    if (m_refreshTimer) m_refreshTimer->stop();
    if (m_cooldownTimer) m_cooldownTimer->stop();
    m_pending.clear();
    if (m_owner) lerp::kit::ThumbnailPool::instance().cancelFor(m_owner);
  }

  void scheduleRefresh() {
    if (m_refreshTimer && !m_refreshTimer->isActive()) {
      m_refreshTimer->start();
    }
  }

  void request(const QString& path, int dim, bool priority, qint64 modifiedMs = 0) {
    if (!m_owner || path.isEmpty() || lerp::kit::ThumbnailPool::instance().isKnownFailed(path)) return;
    if (m_pending.contains(path)) return;
    if (modifiedMs > 0) {
      const qint64 ageMs = QDateTime::currentMSecsSinceEpoch() - modifiedMs;
      if (ageMs >= 0 && ageMs < kCooloffMs) {
        if (m_cooldownTimer && !m_cooldownTimer->isActive()) {
          m_cooldownTimer->start(static_cast<int>(std::clamp<qint64>(kCooloffMs - ageMs + 100, 300, 3200)));
        }
        return;
      }
    }
    if (!priority && m_pending.size() >= kMaxPending) return;

    m_pending.insert(path);
    const std::uint64_t gen = m_generation;
    lerp::kit::ThumbnailPool::instance().request(
        m_owner, path, dim, priority, [this, path, gen](const QImage& img) {
          if (m_generation != gen) return;
          const bool wasFull = (m_pending.size() >= kMaxPending);
          m_pending.erase(path);
          if (!img.isNull() || wasFull) scheduleRefresh();
        });
  }

  [[nodiscard]] bool isPending(const QString& path) const { return m_pending.contains(path); }
  [[nodiscard]] std::size_t pendingCount() const noexcept { return m_pending.size(); }

private:
  QObject* m_owner = nullptr;
  QTimer* m_refreshTimer = nullptr;
  QTimer* m_cooldownTimer = nullptr;
  std::unordered_set<QString> m_pending;
  std::uint64_t m_generation = 0;
};

// Tracks the last applied DirectorySession snapshot to skip metadata-only notifications
// and detect in-place lazy catalogue fact arrivals without full-directory rebuilds.
struct SnapshotTracker {
  std::uint64_t generation = 0;
  luciole::DirectoryStatus status = luciole::DirectoryStatus::Idle;
  std::size_t count = 0;
  bool catalogue = false;
  bool metadataLoading = false;

  void reset() noexcept {
    generation = 0;
    status = luciole::DirectoryStatus::Idle;
    count = 0;
    catalogue = false;
    metadataLoading = false;
  }

  [[nodiscard]] bool isCatalogueFactUpdate(const luciole::DirectorySnapshot& snap) const noexcept {
    return snap.status == luciole::DirectoryStatus::Ready &&
           snap.entries.isCatalogue() &&
           catalogue &&
           snap.generation == generation &&
           status == luciole::DirectoryStatus::Ready &&
           snap.entries.size() == count;
  }

  [[nodiscard]] bool isMetadataOnlyUpdate(const luciole::DirectorySnapshot& snap) const noexcept {
    return snap.status == luciole::DirectoryStatus::Ready &&
           !snap.entries.isCatalogue() &&
           snap.generation == generation &&
           status == luciole::DirectoryStatus::Ready &&
           snap.entries.size() == count &&
           snap.metadataLoading != metadataLoading;
  }

  void record(std::uint64_t gen, bool isReady, std::size_t entryCount, bool isCatalogue) noexcept {
    generation = gen;
    status = isReady ? luciole::DirectoryStatus::Ready : luciole::DirectoryStatus::Loading;
    count = entryCount;
    catalogue = isCatalogue;
  }
};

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
    if (!disp || !disp->alive.load(std::memory_order_acquire)) {
      reply(false, {});
      return;
    }
    Owner* owner = disp->owner.data();
    if (!owner) {
      reply(false, {});
      return;
    }
    lerp::kit::Window* win = getWindow(owner);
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
    if (!disp || !disp->alive.load(std::memory_order_acquire)) return;
    Owner* owner = disp->owner.data();
    if (!owner) return;
    if (lerp::kit::Window* win = getWindow(owner)) {
      win->showToast(QString::fromStdString(msg), lerp::kit::ToastTone::Warning, 6000);
    }
  };
  cbs.onBusyProcesses = [disp, getWindow](const std::string& summary, const std::vector<std::string>&) {
    if (!disp || !disp->alive.load(std::memory_order_acquire)) return;
    Owner* owner = disp->owner.data();
    if (!owner) return;
    if (lerp::kit::Window* win = getWindow(owner)) {
      win->showToast(QString::fromStdString(summary), lerp::kit::ToastTone::Danger, 4800);
    }
  };
  return cbs;
}

} // namespace lerp::files
