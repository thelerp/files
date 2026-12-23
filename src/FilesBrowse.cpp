// Directory/Trash/Recent scanning, recursive folder-size worker, selection,
// recursive search, keyboard navigation, and item activation.
#include "FilesApp.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QProcess>
#include <QRegularExpression>
#include <QUrl>

#include <algorithm>
#include <cstring>
#include <deque>
#include <set>
#include <thread>
#include <unordered_set>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

QVector<lerp::files::FileEntry> scanTrashEntriesSync() {
  const auto items = lerp::files::gio::listTrashItems();
  QVector<lerp::files::FileEntry> out;
  out.reserve(static_cast<qsizetype>(items.size()));
  for (const auto& it : items) {
    lerp::files::FileEntry e;
    e.name = QString::fromStdString(it.displayName);
    e.trashUri = QString::fromStdString(it.uri);
    e.path = it.localPath.empty() ? e.trashUri : QString::fromStdString(it.localPath);
    e.origPath = QString::fromStdString(it.origPath);
    e.isDir = it.isDir;
    e.isSymlink = it.isSymlink;
    e.sizeBytes = it.sizeBytes;
    e.sizeText = it.isDir ? QStringLiteral("—") : lerp::files::formatBytes(it.sizeBytes);
    e.modifiedMs = it.modifiedMs;
    e.modifiedText = it.modifiedMs > 0 ? lerp::files::formatModified(QDateTime::fromMSecsSinceEpoch(it.modifiedMs))
                                       : QStringLiteral("—");
    const QString suffix = QFileInfo(e.name).suffix().toLower();
    e.mimeType = it.mimeType.empty()
        ? (it.isDir ? QStringLiteral("inode/directory") : QStringLiteral("application/octet-stream"))
        : QString::fromStdString(it.mimeType);
    e.iconName = lerp::files::iconNameForEntry(e.isDir, suffix, e.mimeType);
    e.typeText = lerp::files::typeTextForEntry(e.isDir, e.isSymlink, suffix, e.mimeType);
    e.hasThumb = !e.isDir && !it.localPath.empty() && lerp::files::isThumbnailableSuffix(suffix);
    out.append(std::move(e));
  }
  return out;
}

QVector<lerp::files::FileEntry> scanRecentFilesSync() {
  QVector<lerp::files::FileEntry> all;
  const QString xbelPath = QDir::homePath() + QStringLiteral("/.local/share/recently-used.xbel");
  QFile xf(xbelPath);
  if (xf.open(QIODevice::ReadOnly | QIODevice::Text)) {
    const QString xml = QString::fromUtf8(xf.readAll());
    static const QRegularExpression kBmRe(
        QStringLiteral("<bookmark\\s+[^>]*href=\"(file://[^\"]+)\"[^>]*>"));
    static const QRegularExpression kModRe(QStringLiteral("modified=\"([^\"]+)\""));
    static const QRegularExpression kVisRe(QStringLiteral("visited=\"([^\"]+)\""));
    std::set<QString> seen;
    QMimeDatabase mimeDb;
    auto it = kBmRe.globalMatch(xml);
    while (it.hasNext()) {
      const auto m = it.next();
      const QString tag = m.captured(0);
      const QUrl u(m.captured(1));
      if (!u.isLocalFile()) continue;
      const QString lp = QDir::cleanPath(u.toLocalFile());
      if (lp.isEmpty() || !seen.insert(lp).second) continue;
      const QFileInfo fi(lp);
      if (!fi.exists() || fi.isDir()) continue;

      qint64 recencyMs = fi.lastModified().toMSecsSinceEpoch();
      const auto vm = kVisRe.match(tag);
      const auto mm = kModRe.match(tag);
      const QString iso = vm.hasMatch() ? vm.captured(1) : (mm.hasMatch() ? mm.captured(1) : QString());
      if (!iso.isEmpty()) {
        const QDateTime dt = QDateTime::fromString(iso, Qt::ISODate);
        if (dt.isValid()) recencyMs = dt.toMSecsSinceEpoch();
      }

      lerp::files::FileEntry e;
      e.name = fi.fileName();
      e.path = lp;
      e.origPath = fi.absolutePath();
      e.isSymlink = fi.isSymLink();
      e.isExecutable = fi.isExecutable();
      e.isHidden = e.name.startsWith(QLatin1Char('.'));
      e.sizeBytes = fi.size();
      e.sizeText = lerp::files::formatBytes(e.sizeBytes);
      e.modifiedMs = recencyMs;
      e.modifiedText = lerp::files::formatModified(QDateTime::fromMSecsSinceEpoch(recencyMs));
      const QString lowSuf = fi.suffix().toLower();
      const QMimeType mt = mimeDb.mimeTypeForFile(fi, lowSuf.isEmpty() ? QMimeDatabase::MatchDefault
                                                                       : QMimeDatabase::MatchExtension);
      e.mimeType = mt.name();
      e.iconName = lerp::files::iconNameForEntry(false, lowSuf, e.mimeType);
      e.typeText = lerp::files::typeTextForEntry(false, e.isSymlink, lowSuf, e.mimeType);
      e.hasThumb = lerp::files::isThumbnailableSuffix(lowSuf);
      all.append(std::move(e));
    }
  }

  if (all.isEmpty()) {
    const QString home = QDir::homePath();
    const QStringList roots = {
        home + QStringLiteral("/Downloads"),
        home + QStringLiteral("/Documents"),
        home + QStringLiteral("/Desktop"),
        home + QStringLiteral("/Pictures"),
        home + QStringLiteral("/Videos"),
    };
    for (const QString& dir : roots) {
      if (!QFileInfo(dir).isDir()) continue;
      QVector<lerp::files::FileEntry> batch = lerp::files::scanDirectorySync(dir, false, false, nullptr);
      for (auto& e : batch) {
        if (!e.isDir) {
          e.origPath = dir;
          all.append(std::move(e));
        }
      }
    }
  }
  std::sort(all.begin(), all.end(), [](const lerp::files::FileEntry& a, const lerp::files::FileEntry& b) {
    return a.modifiedMs > b.modifiedMs;
  });
  if (all.size() > 100) all.resize(100);
  return all;
}

bool isVirtualOrPseudoRoot(const std::string& p) {
  static constexpr const char* kSkip[] = {
      "/proc", "/sys", "/dev", "/run", "/mnt", "/media", "/snap",
  };
  if (p.find("/gvfs/") != std::string::npos || p.ends_with("/gvfs")) return true;
  for (const char* prefix : kSkip) {
    const std::size_t n = std::strlen(prefix);
    if (p == prefix || (p.size() > n && p.compare(0, n, prefix) == 0 && p[n] == '/')) {
      return true;
    }
  }
  return false;
}

std::int64_t computeFolderSizeCapped(const std::filesystem::path& root, std::atomic<std::uint64_t>& genFlag,
                                     std::uint64_t expectedGen, int maxEntries,
                                     int* remainingBudget) {
  const std::string rootStr = root.string();
  if (isVirtualOrPseudoRoot(rootStr)) return -2;
  std::error_code ec;
  std::int64_t total = 0;
  int visited = 0;
  std::filesystem::recursive_directory_iterator it(
      root, std::filesystem::directory_options::skip_permission_denied, ec);
  std::filesystem::recursive_directory_iterator end;
  while (!ec && it != end) {
    if (genFlag.load(std::memory_order_acquire) != expectedGen) return -1;
    if (++visited > maxEntries) break;
    if (remainingBudget && --(*remainingBudget) <= 0) break;
    std::error_code fEc;
    if (it->is_symlink(fEc) || fEc) {
      it.increment(ec);
      continue;
    }
    if (it->is_directory(fEc) && !fEc && isVirtualOrPseudoRoot(it->path().string())) {
      it.disable_recursion_pending();
      it.increment(ec);
      continue;
    }
    if (it->is_regular_file(fEc) && !fEc) {
      const auto sz = it->file_size(fEc);
      if (!fEc) total += static_cast<std::int64_t>(sz);
    }
    it.increment(ec);
  }
  return total;
}

void FilesApp::invalidateFolderSizeCacheFor(const QString& dirPath) {
  std::lock_guard<std::mutex> lk(m_async->sizeCacheMu);
  m_async->folderSizeCache.erase(dirPath.toStdString());
}

void FilesApp::reloadDir() {
  const QString dir = m_currentDir;
  m_async->scanGen.fetch_add(1, std::memory_order_acq_rel);
  m_async->folderSizeGen.fetch_add(1, std::memory_order_acq_rel);
  m_async->projectionGen.fetch_add(1, std::memory_order_acq_rel);
  m_async->searchGen.fetch_add(1, std::memory_order_acq_rel);
  if (m_recursiveSearch) m_recursiveSearch->cancel();
  m_thumbScheduler.reset();
  m_snapTracker.reset();
  m_catalogueLookup.clear();
  m_deferredDirReload = false;
  m_baseEntries.clear();

  if (dir == networkVirtualPath()) {
    if (m_dirSession) m_dirSession->cancel();
    if (m_networkListing) m_networkListing->start();
    return;
  }

  if (m_dirSession) {
    updateCataloguePolicy();
    m_dirSession->open(FileEngine::locationFromPathOrUri(dir));
  }
}

void FilesApp::startFolderSizeWorker(std::uint64_t gen) {
  // Only measure recursive folder sizes when the Size column is visible (List view)
  // or explicitly sorting by Size.
  if (m_viewMode != ViewMode::List && m_sortKey != SortKey::Size) return;
  // Collect uncached non-virtual directories in current display order (up to 24 folders)
  std::vector<QString> dirsToMeasure;
  dirsToMeasure.reserve(24);
  {
    std::lock_guard<std::mutex> lk(m_async->sizeCacheMu);
    for (int idx : m_filtered) {
      if (dirsToMeasure.size() >= 24) break;
      const auto& e = m_entries[idx];
      const std::string pStd = QFile::encodeName(e.path).toStdString();
      if (e.isDir && !e.isSymlink && !isVirtualOrPseudoRoot(pStd) &&
          m_async->folderSizeCache.find(pStd) == m_async->folderSizeCache.end()) {
        dirsToMeasure.push_back(e.path);
      }
    }
  }
  if (dirsToMeasure.empty()) return;

  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, dirs = std::move(dirsToMeasure), gen]() {
    std::vector<std::pair<QString, std::int64_t>> batch;
    batch.reserve(8);
    int totalBudget = 80000;

    auto flushBatch = [&]() {
      if (batch.empty()) return;
      auto payload = std::move(batch);
      batch.clear();
      UiDispatcher<FilesApp>::post(disp, [disp, async, payload = std::move(payload), gen]() {
        FilesApp* self = disp->owner.data();
        if (!self || async->folderSizeGen.load(std::memory_order_acquire) != gen) return;
        bool changed = false;
        for (const auto& [path, bytes] : payload) {
          if (auto* e = self->findEntryByPath(path)) {
            e->sizeBytes = bytes;
            e->sizeText = lerp::files::formatBytes(bytes);
            changed = true;
          }
        }
        if (changed) {
          if (self->m_sortKey == SortKey::Size) self->applyFilterAndSort();
          else self->refreshAllViews();
          if (!self->m_selectedPath.isEmpty()) self->updatePreviewPane();
        }
      });
    };

    for (const QString& p : dirs) {
      if (totalBudget <= 0 || !disp->alive.load(std::memory_order_acquire) ||
          async->folderSizeGen.load(std::memory_order_acquire) != gen) {
        return;
      }
      const std::int64_t sz = computeFolderSizeCapped(
          std::filesystem::path(p.toStdString()), async->folderSizeGen, gen, 25000, &totalBudget);
      if (sz == -1) return;
      if (sz < 0) continue;
      {
        std::lock_guard<std::mutex> lk(async->sizeCacheMu);
        if (async->folderSizeCache.size() >= 2048) async->folderSizeCache.clear();
        async->folderSizeCache[p.toStdString()] = sz;
      }
      batch.emplace_back(p, sz);
      if (batch.size() >= 6) flushBatch();
    }
    flushBatch();
  }).detach();
}

// Selection, Keyboard Navigation & Type-to-Search
void FilesApp::clearSelection() {
  if (m_multiSelected.empty() && m_selectedPath.isEmpty()) return;
  m_multiSelected.clear();
  m_selectedPath.clear();
  m_cursorIdx = -1;
  m_anchorIdx = -1;
  refreshAllViews();
  updatePreviewPane();
  updateStatusLabel();
}

bool FilesApp::isSelectedPath(const QString& p) const {
  if (!m_multiSelected.empty()) return m_multiSelected.count(p) > 0;
  return p == m_selectedPath;
}

bool FilesApp::isCutPath(const QString& p) const {
  return m_clipCut && m_clipPaths.count(p) > 0;
}

std::vector<QString> FilesApp::selectedPaths() const {
  std::vector<QString> out;
  if (!m_multiSelected.empty()) {
    out.reserve(m_multiSelected.size());
    // Preserve visual display order (critical for Batch Rename numbering!)
    std::unordered_set<QString> emitted;
    emitted.reserve(m_multiSelected.size());
    for (int idx : m_filtered) {
      const QString& p = m_entries[static_cast<qsizetype>(idx)].path;
      if (m_multiSelected.count(p) > 0 && emitted.insert(p).second) out.push_back(p);
    }
    for (const QString& p : m_multiSelected) {
      if (emitted.insert(p).second) out.push_back(p);
    }
  } else if (!m_selectedPath.isEmpty()) {
    out.push_back(m_selectedPath);
  }
  return out;
}

void FilesApp::scrollCursorIntoView(int idx) {
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return;
  if (m_viewMode == ViewMode::List) m_listView->scrollToIndex(idx);
  else if (m_viewMode == ViewMode::Grid) m_gridView->scrollToIndex(idx);
  else if (m_viewMode == ViewMode::Columns && m_millerCols[1]) m_millerCols[1]->scrollToIndex(idx);
}

void FilesApp::setSingleSelection(int idx, bool scroll) {
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_entries[m_filtered[static_cast<std::size_t>(idx)]];
  m_multiSelected.clear();
  m_selectedPath = e.path;
  m_cursorIdx = idx;
  m_anchorIdx = idx;
  if (scroll) scrollCursorIntoView(idx);
  refreshAllViews();
  updatePreviewPane();
  updateStatusLabel();
  if (m_viewMode == ViewMode::Columns && e.isDir) {
    loadMillerChild(e.path);
  } else if (m_viewMode == ViewMode::Columns) {
    m_millerChildEntries.clear();
    if (m_millerCols[2]) m_millerCols[2]->setCount(0);
  }
}

void FilesApp::selectRangeTo(int idx, bool scroll) {
  if (m_filtered.empty()) return;
  idx = std::clamp(idx, 0, static_cast<int>(m_filtered.size()) - 1);
  const int anchor = (m_anchorIdx >= 0 && m_anchorIdx < static_cast<int>(m_filtered.size())) ? m_anchorIdx : idx;
  const int lo = std::min(anchor, idx);
  const int hi = std::max(anchor, idx);
  m_multiSelected.clear();
  for (int i = lo; i <= hi; ++i) {
    m_multiSelected.insert(m_entries[m_filtered[static_cast<std::size_t>(i)]].path);
  }
  m_cursorIdx = idx;
  m_anchorIdx = anchor;
  m_selectedPath = m_entries[m_filtered[static_cast<std::size_t>(idx)]].path;
  if (scroll) scrollCursorIntoView(idx);
  refreshAllViews();
  updatePreviewPane();
  updateStatusLabel();
}

void FilesApp::selectByPath(const QString& path, bool scroll) {
  for (int i = 0; i < static_cast<int>(m_filtered.size()); ++i) {
    if (m_entries[m_filtered[static_cast<std::size_t>(i)]].path == path) {
      setSingleSelection(i, scroll);
      return;
    }
  }
}

void FilesApp::selectAllFiltered() {
  m_multiSelected.clear();
  for (int idx : m_filtered) {
    m_multiSelected.insert(m_entries[static_cast<qsizetype>(idx)].path);
  }
  if (!m_filtered.empty()) {
    m_cursorIdx = 0;
    m_anchorIdx = 0;
    m_selectedPath = m_entries[m_filtered[0]].path;
  }
  refreshAllViews();
  updatePreviewPane();
  updateStatusLabel();
}

void FilesApp::selectForContextMenu(int filteredIdx) {
  if (filteredIdx < 0 || filteredIdx >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_entries[m_filtered[static_cast<std::size_t>(filteredIdx)]];
  if (m_multiSelected.count(e.path) > 0) {
    m_selectedPath = e.path;
    m_cursorIdx = filteredIdx;
    return;
  }
  setSingleSelection(filteredIdx, false);
}

void FilesApp::onRowClicked(int filteredIdx, Qt::KeyboardModifiers mods, Qt::MouseButton btn) {
  if (filteredIdx < 0 || filteredIdx >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_entries[m_filtered[static_cast<std::size_t>(filteredIdx)]];
  if (btn == Qt::MiddleButton) {
    if (e.isDir) openNewTab(e.path, false);
    return;
  }
  if (mods & Qt::ShiftModifier) {
    selectRangeTo(filteredIdx, false);
    return;
  }
  if (m_selectMode || (mods & Qt::ControlModifier)) {
    if (m_multiSelected.empty() && !m_selectedPath.isEmpty()) {
      m_multiSelected.insert(m_selectedPath);
    }
    if (m_multiSelected.count(e.path)) {
      m_multiSelected.erase(e.path);
    } else {
      m_multiSelected.insert(e.path);
    }
    if (m_multiSelected.empty()) {
      m_selectedPath.clear();
    } else if (m_multiSelected.count(e.path)) {
      m_selectedPath = e.path;
    } else {
      m_selectedPath = *m_multiSelected.begin();
    }
    m_cursorIdx = filteredIdx;
    if (m_anchorIdx < 0) m_anchorIdx = filteredIdx;
    refreshAllViews();
    updatePreviewPane();
    updateStatusLabel();
    return;
  }
  setSingleSelection(filteredIdx, false);
}

void FilesApp::invertSelection() {
  std::unordered_set<QString> next;
  next.reserve(m_filtered.size());
  for (int idx : m_filtered) {
    const QString& p = m_entries[static_cast<qsizetype>(idx)].path;
    if (!isSelectedPath(p)) next.insert(p);
  }
  m_multiSelected = std::move(next);
  m_selectedPath = m_multiSelected.empty() ? QString() : *m_multiSelected.begin();
  refreshAllViews();
  updatePreviewPane();
  updateStatusLabel();
}

void FilesApp::openSearchBar(const QString& initialText, bool selectAll) {
  if (m_pathBarOpen) closePathBar();
  const bool wasOpen = m_searchBarOpen;
  m_searchBarOpen = true;
  updateCataloguePolicy();
  m_crumbBar->setVisibleInLayout(false);
  m_searchBox->setVisible(true);
  if (m_searchToggleBtn) m_searchToggleBtn->setActive(true);
  if (!wasOpen) {
    m_win->relayoutIfDirty(true);
    Motion::fadeIn(m_searchBox, 135, 0.985);
  }
  if (!initialText.isEmpty()) {
    const QString nextQ = m_searchBox->text() + initialText;
    m_searchBox->setText(nextQ);
    m_searchBox->focusInput();
    m_searchBox->setCursorPosition(static_cast<int>(nextQ.size()));
  } else {
    m_searchBox->focusInput();
    if (selectAll) m_searchBox->selectAll();
  }
}

void FilesApp::startRecursiveSearchIfNeeded(const QString& query) {
  m_async->searchGen.fetch_add(1, std::memory_order_acq_rel);
  if (m_recursiveSearch) m_recursiveSearch->cancel();
  if (query.size() < 2 || isVirtualDir(m_currentDir) || m_currentDir.isEmpty()) {
    if (!m_baseEntries.isEmpty() && m_entries.size() != m_baseEntries.size()) {
      m_entries = m_baseEntries;
      rebuildPathIndex();
    }
    applyFilterAndSort();
    return;
  }
  // Filter current folder synchronously first for instant 0ms response!
  m_entries = m_baseEntries;
  rebuildPathIndex();
  applyFilterAndSort();

  // Delegate recursive search to engine (works natively on local AND SMB/SFTP/MTP locations!)
  if (m_recursiveSearch) {
    m_recursiveSearch->start(FileEngine::locationFromPathOrUri(m_currentDir), query.toStdString(), m_showHidden);
  }
}

void FilesApp::closeSearchBar() {
  m_async->searchGen.fetch_add(1, std::memory_order_acq_rel);
  m_searchBarOpen = false;
  m_searchBox->clearFocus();
  m_filterQuery.clear();
  m_searchBox->clear();
  m_searchBox->setVisible(false);
  if (!m_baseEntries.isEmpty()) {
    m_entries = m_baseEntries;
    rebuildPathIndex();
  }
  updateCataloguePolicy();
  if (m_searchToggleBtn) m_searchToggleBtn->setActive(false);
  if (!m_pathBarOpen) {
    m_crumbBar->setVisibleInLayout(true);
    Motion::fadeIn(m_crumbBar, 130, 0.99);
  }
  m_win->relayoutIfDirty(true);
}

void FilesApp::clearSearchPreservingSelection() {
  const QString keep = m_selectedPath;
  const bool hadQuery = !m_filterQuery.isEmpty() || !m_searchBox->text().isEmpty();
  const bool deferred = std::exchange(m_deferredDirReload, false);
  closeSearchBar();
  if (deferred) {
    if (!keep.isEmpty()) m_pendingSelectPath = keep;
    reloadDir();
  } else if (hadQuery) {
    applyFilterAndSort();
    if (!keep.isEmpty()) selectByPath(keep, true);
  }
}

bool FilesApp::handleViewKeyPress(int key, Qt::KeyboardModifiers mods, const QString& text) {
  const int cnt = static_cast<int>(m_filtered.size());

  if (key == Qt::Key_Escape) {
    if (m_searchBarOpen || !m_filterQuery.isEmpty()) {
      clearSearchPreservingSelection();
      return true;
    }
    if (!m_multiSelected.empty() || !m_selectedPath.isEmpty()) {
      clearSelection();
      return true;
    }
    return false;
  }

  // Space: quick preview toggle; Ctrl+Space toggles focused item selection.
  if (key == Qt::Key_Space && (mods & Qt::ControlModifier)) {
    if (m_cursorIdx >= 0 && m_cursorIdx < cnt) {
      const QString p = m_entries[m_filtered[static_cast<std::size_t>(m_cursorIdx)]].path;
      if (m_multiSelected.empty() && !m_selectedPath.isEmpty()) {
        m_multiSelected.insert(m_selectedPath);
      }
      if (m_multiSelected.count(p)) m_multiSelected.erase(p);
      else m_multiSelected.insert(p);
      if (m_multiSelected.empty()) m_selectedPath.clear();
      else if (m_multiSelected.count(p)) m_selectedPath = p;
      else m_selectedPath = *m_multiSelected.begin();
      refreshAllViews();
      updatePreviewPane();
      updateStatusLabel();
      return true;
    }
  } else if (key == Qt::Key_Space && mods == Qt::NoModifier) {
    togglePreview();
    return true;
  }

  // '/' or '~' opens inline path bar pre-filled.
  if ((mods == Qt::NoModifier || mods == Qt::ShiftModifier) && (text == QLatin1String("/") || text == QLatin1String("~"))) {
    openPathBar(text == QLatin1String("~") ? QStringLiteral("~/") : QStringLiteral("/"), false);
    return true;
  }

  // Enter / Return: activate selected item (Ctrl+Enter opens folder in new tab).
  if (key == Qt::Key_Return || key == Qt::Key_Enter) {
    if (cnt == 0) return false;
    const int idx = (m_cursorIdx >= 0 && m_cursorIdx < cnt) ? m_cursorIdx : 0;
    const auto& e = m_entries[m_filtered[static_cast<std::size_t>(idx)]];
    if ((mods & Qt::ControlModifier) && e.isDir) {
      openNewTab(e.path, true);
    } else {
      activateRow(idx);
    }
    return true;
  }

  // Menu / Shift+F10: open context menu for selected item.
  if (key == Qt::Key_Menu || (key == Qt::Key_F10 && (mods & Qt::ShiftModifier))) {
    if (m_cursorIdx >= 0 && m_cursorIdx < cnt) {
      openItemMenu(m_cursorIdx, QPointF(m_win->width() * 0.45, m_win->height() * 0.35));
      return true;
    }
  }

  // 1D/2D Arrow, Home, End, PageUp, PageDown navigation + Shift range selection.
  const bool shift = (mods & Qt::ShiftModifier) != 0;
  const bool ctrl = (mods & Qt::ControlModifier) != 0;
  const bool alt = (mods & Qt::AltModifier) != 0;
  if (!alt && cnt > 0) {
    int next = m_cursorIdx;
    bool navKey = false;
    const int cols = (m_viewMode == ViewMode::Grid) ? std::max(1, m_gridView->columns()) : 1;
    const int pageRows = (m_viewMode == ViewMode::Grid) ? m_gridView->visibleRows() : m_listView->visibleRows();

    if (key == Qt::Key_Down) {
      navKey = true;
      next = (m_cursorIdx < 0) ? 0 : std::min(cnt - 1, m_cursorIdx + cols);
    } else if (key == Qt::Key_Up) {
      navKey = true;
      next = (m_cursorIdx < 0) ? cnt - 1 : std::max(0, m_cursorIdx - cols);
    } else if (key == Qt::Key_Right) {
      if (m_viewMode == ViewMode::Columns) {
        const auto* e = findSelectedEntry();
        if (e && e->isDir) { navigateTo(e->path, true); return true; }
      } else if (m_viewMode == ViewMode::Grid) {
        navKey = true;
        next = (m_cursorIdx < 0) ? 0 : std::min(cnt - 1, m_cursorIdx + 1);
      }
    } else if (key == Qt::Key_Left) {
      if (m_viewMode == ViewMode::Columns) {
        goUp();
        return true;
      } else if (m_viewMode == ViewMode::Grid) {
        navKey = true;
        next = (m_cursorIdx < 0) ? 0 : std::max(0, m_cursorIdx - 1);
      }
    } else if (key == Qt::Key_Home) {
      navKey = true;
      next = 0;
    } else if (key == Qt::Key_End) {
      navKey = true;
      next = cnt - 1;
    } else if (key == Qt::Key_PageDown) {
      navKey = true;
      next = (m_cursorIdx < 0) ? 0 : std::min(cnt - 1, m_cursorIdx + std::max(1, pageRows) * cols);
    } else if (key == Qt::Key_PageUp) {
      navKey = true;
      next = (m_cursorIdx < 0) ? 0 : std::max(0, m_cursorIdx - std::max(1, pageRows) * cols);
    }

    if (navKey) {
      if (shift) {
        selectRangeTo(next, true);
      } else if (ctrl) {
        m_cursorIdx = next;
        scrollCursorIntoView(next);
        refreshAllViews();
      } else {
        setSingleSelection(next, true);
      }
      return true;
    }
  }

  // Type-to-search: any printable character opens inline search immediately.
  if ((mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == 0 && !text.isEmpty()) {
    const QChar ch = text.at(0);
    if (ch.isPrint() && !ch.isSpace()) {
      openSearchBar(text, false);
      return true;
    }
  }
  return false;
}

const lerp::files::FileEntry* FilesApp::findSelectedEntry() const {
  if (m_selectedPath.isEmpty()) return nullptr;
  if (const auto* e = findEntryByPath(m_selectedPath)) return e;
  for (const auto& e : m_millerChildEntries) {
    if (e.path == m_selectedPath) return &e;
  }
  for (const auto& e : m_splitEntries) {
    if (e.path == m_selectedPath) return &e;
  }
  return nullptr;
}

void FilesApp::launchFileOrNotify(const lerp::files::FileEntry& e) {
  const bool brokenSymlink =
      e.isBrokenSymlink || (e.isSymlink && !FileEngine::isUriLocation(e.path) && !QFileInfo::exists(e.path));
  if (brokenSymlink) {
    ConfirmDialogSpec spec;
    spec.title = QStringLiteral("Broken Symbolic Link");
    spec.message = QStringLiteral("“%1” points to a target that no longer exists. Move this broken link to Trash?").arg(e.name);
    spec.confirmLabel = QStringLiteral("Move to Trash");
    spec.danger = true;
    spec.onConfirm = [this]() { trashSelected(); };
    showConfirmDialog(m_win, spec);
    return;
  }
  if (isTrashDir()) {
    m_win->showToast(QStringLiteral("Restore item from Trash before opening"), ToastTone::Neutral, 2200);
    return;
  }
  std::string err;
  if (!lerp::files::gio::launchPath(e.path.toStdString(), &err)) {
    m_win->showToast(err.empty() ? QStringLiteral("No application registered for “%1”").arg(e.name)
                                 : QString::fromStdString(err),
                     ToastTone::Warning, 3400);
  }
}

void FilesApp::runExecutableFile(const QString& path, bool inTerminal) {
  const QFileInfo fi(path);
  if (!fi.exists()) return;
  if (inTerminal) {
    const auto [bin, label] = detectTerminal();
    if (!bin.isEmpty() && QProcess::startDetached(bin, {QStringLiteral("-e"), path}, fi.absolutePath())) return;
  }
  if (!QProcess::startDetached(path, {}, fi.absolutePath())) {
    m_win->showToast(QStringLiteral("Could not execute “%1”").arg(fi.fileName()), ToastTone::Danger, 3000);
  }
}

void FilesApp::activateRow(int filteredIdx) {
  if (filteredIdx < 0 || filteredIdx >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_entries[m_filtered[static_cast<std::size_t>(filteredIdx)]];
  if (e.isDir && !isTrashDir()) navigateTo(e.path, true);
  else launchFileOrNotify(e);
}

void FilesApp::activateSelected() {
  const auto* e = findSelectedEntry();
  if (!e) return;
  if (e->isDir && !isTrashDir()) navigateTo(e->path, true);
  else launchFileOrNotify(*e);
}

} // namespace lerp::files
