// File operations: Drag & Drop, Trash/Restore/Empty/Delete, Clipboard,
// Transfers, Symlinks, Archive Extraction, and Proof-Based Undo/Redo
// all backed by lerp-files-engine (FileEngine).
#include "FilesApp.hpp"

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMimeData>
#include <QUrl>

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

// Drag & Drop
DragPayload FilesApp::makeDragPayloadForEntry(const lerp::files::FileEntry* e) {
  DragPayload payload;
  if (!e || e->path.isEmpty() || isVirtualDir(e->path)) return payload;
  if (!pathExistsOrSymlink(e->path)) return payload;
  payload.urls.push_back(QUrl::fromLocalFile(e->path));
  payload.badgeText = e->name;
  QImage thumb;
  if (ThumbnailPool::instance().tryGet(e->path, 48, thumb)) payload.preview = thumb;
  payload.allowMove = !isTrashDir();
  return payload;
}

DragPayload FilesApp::makeDragPayloadForRow(int idx) {
  DragPayload payload;
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return payload;
  const auto& entry = m_entries[static_cast<qsizetype>(m_filtered[static_cast<std::size_t>(idx)])];
  if (entry.path.isEmpty() || isVirtualDir(entry.path)) return payload;

  std::vector<QString> paths;
  if (m_multiSelected.count(entry.path) > 0 || entry.path == m_selectedPath) {
    paths = selectedPaths();
  } else {
    m_multiSelected.clear();
    m_multiSelected.insert(entry.path);
    m_selectedPath = entry.path;
    m_cursorIdx = idx;
    m_anchorIdx = idx;
    refreshAllViews();
    updateStatusLabel();
    paths.push_back(entry.path);
  }

  for (const QString& p : paths) {
    if (!p.isEmpty() && !isVirtualDir(p) && pathExistsOrSymlink(p)) {
      payload.urls.push_back(QUrl::fromLocalFile(p));
    }
  }
  if (payload.urls.isEmpty()) return payload;
  payload.badgeText = (payload.urls.size() == 1)
      ? entry.name
      : QStringLiteral("%1 items").arg(payload.urls.size());
  QImage thumb;
  if (ThumbnailPool::instance().tryGet(entry.path, 48, thumb)) payload.preview = thumb;
  payload.allowMove = !isTrashDir();
  return payload;
}

bool FilesApp::canDropIntoDir(const QString& destDir, const QList<QUrl>& urls) const {
  if (destDir.isEmpty() || isVirtualDir(destDir) || !QFileInfo(destDir).isDir()) return false;
  const QString cleanDest = QDir::cleanPath(destDir);
  for (const QUrl& u : urls) {
    if (!u.isLocalFile()) continue;
    const QString src = QDir::cleanPath(u.toLocalFile());
    if (src.isEmpty() || !pathExistsOrSymlink(src)) continue;
    if (src == cleanDest || cleanDest.startsWith(src + QLatin1Char('/'))) continue;
    return true;
  }
  return false;
}

bool FilesApp::canDropOnRow(int idx, const QList<QUrl>& urls) const {
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return false;
  const auto& e = m_entries[static_cast<qsizetype>(m_filtered[static_cast<std::size_t>(idx)])];
  return e.isDir && !isTrashDir() && canDropIntoDir(e.path, urls);
}

void FilesApp::handleDropOnRow(int idx, const QList<QUrl>& urls, Qt::DropAction act) {
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_entries[static_cast<qsizetype>(m_filtered[static_cast<std::size_t>(idx)])];
  if (!e.isDir || isTrashDir()) return;
  handleDroppedUrls(urls, e.path, act);
}

void FilesApp::handleDroppedUrls(const QList<QUrl>& urls, const QString& destDir, Qt::DropAction action) {
  if (destDir.isEmpty() || isVirtualDir(destDir) || !QFileInfo(destDir).isDir()) return;
  const QString cleanDest = QDir::cleanPath(destDir);
  std::vector<QString> validSrcs;
  for (const QUrl& u : urls) {
    if (!u.isLocalFile()) continue;
    const QString src = QDir::cleanPath(u.toLocalFile());
    if (src.isEmpty() || !pathExistsOrSymlink(src)) continue;
    validSrcs.push_back(src);
  }
  if (validSrcs.empty()) return;

  // Ctrl forces Copy, Shift forces Move; otherwise Move only when ALL sources share dest's filesystem.
  const Qt::KeyboardModifiers mods = QGuiApplication::keyboardModifiers();
  bool doMove = false;
  if (mods & Qt::ControlModifier) {
    doMove = false;
  } else if ((mods & Qt::ShiftModifier) || action == Qt::MoveAction) {
    doMove = true;
  } else {
    struct stat stDst{};
    const QByteArray dstEnc = QFile::encodeName(cleanDest);
    if (::stat(dstEnc.constData(), &stDst) == 0) {
      bool allSameDev = true;
      for (const QString& s : validSrcs) {
        struct stat stSrc{};
        const QByteArray srcEnc = QFile::encodeName(s);
        if (::lstat(srcEnc.constData(), &stSrc) != 0 || stSrc.st_dev != stDst.st_dev) {
          allSameDev = false;
          break;
        }
      }
      doMove = allSameDev;
    }
  }

  if (doMove) {
    std::vector<QString> filtered;
    for (const QString& s : validSrcs) {
      if (QDir::cleanPath(QFileInfo(s).absolutePath()) != cleanDest) filtered.push_back(s);
    }
    if (filtered.empty()) return;
    validSrcs = std::move(filtered);
  }
  transferPathsToDir(std::move(validSrcs), cleanDest, doMove);
}

void FilesApp::handleDropToTrash(const QList<QUrl>& urls) {
  std::vector<QString> paths;
  for (const QUrl& u : urls) {
    if (!u.isLocalFile()) continue;
    const QString src = QDir::cleanPath(u.toLocalFile());
    if (!src.isEmpty() && pathExistsOrSymlink(src)) paths.push_back(src);
  }
  if (!paths.empty()) trashPaths(paths);
}

// Trash, Restore & Permanent Delete
void FilesApp::trashSelected() {
  if (isTrashDir()) {
    permanentDeleteSelected();
    return;
  }
  const std::vector<QString> sel = selectedPaths();
  if (sel.empty()) return;
  m_multiSelected.clear();
  m_selectedPath.clear();
  m_cursorIdx = -1;
  updateStatusLabel();
  trashPaths(sel);
}

void FilesApp::trashPaths(const std::vector<QString>& sel) {
  if (sel.empty() || !m_engine) return;
  invalidateFolderSizeCacheFor(m_currentDir);
  m_engine->trashPaths(sel);
}

void FilesApp::restoreSelectedFromTrash() {
  if (!isTrashDir() || !m_engine) return;
  const std::vector<QString> sel = selectedPaths();
  if (sel.empty()) return;

  std::vector<luciole::DirectoryEntry> entries;
  entries.reserve(sel.size());
  for (const QString& p : sel) {
    for (const auto& e : m_entries) {
      if (e.path == p && !e.trashUri.isEmpty()) {
        entries.push_back(FileEngine::makeTrashEntry(e.trashUri, e.name, e.origPath, e.isDir, e.isSymlink));
        break;
      }
    }
  }
  if (entries.empty()) return;
  m_multiSelected.clear();
  m_selectedPath.clear();
  m_cursorIdx = -1;
  updateStatusLabel();
  m_engine->restoreTrashEntries(std::move(entries));
}

void FilesApp::restoreTrashUris(const std::vector<QString>& trashUris) {
  if (trashUris.empty() || !m_engine) return;
  std::vector<luciole::DirectoryEntry> entries;
  entries.reserve(trashUris.size());
  for (const QString& uri : trashUris) {
    entries.push_back(FileEngine::makeTrashEntry(uri, QFileInfo(uri).fileName(), {}, false, false));
  }
  m_engine->restoreTrashEntries(std::move(entries));
}

void FilesApp::confirmEmptyTrash() {
  ConfirmDialogSpec spec;
  spec.title = QStringLiteral("Empty Trash?");
  spec.message = QStringLiteral("All items in the Trash across all mounted drives will be permanently deleted and cannot be recovered.");
  spec.confirmLabel = QStringLiteral("Empty Trash");
  spec.danger = true;
  spec.onConfirm = [this]() {
    if (m_engine) m_engine->emptyTrash();
  };
  showConfirmDialog(m_win, spec);
}

void FilesApp::executePermanentDelete(const std::vector<QString>& targets, bool areTrashUris) {
  if (targets.empty() || !m_engine) return;
  m_multiSelected.clear();
  m_selectedPath.clear();
  m_cursorIdx = -1;
  updateStatusLabel();
  invalidateFolderSizeCacheFor(m_currentDir);

  std::vector<luciole::DirectoryEntry> entries;
  entries.reserve(targets.size());
  if (areTrashUris) {
    for (const QString& uri : targets) {
      QString dispName = QFileInfo(uri).fileName();
      QString orig;
      bool isDir = false;
      bool isSym = false;
      for (const auto& e : m_entries) {
        if (e.trashUri == uri) {
          dispName = e.name;
          orig = e.origPath;
          isDir = e.isDir;
          isSym = e.isSymlink;
          break;
        }
      }
      entries.push_back(FileEngine::makeTrashEntry(uri, dispName, orig, isDir, isSym));
    }
  } else {
    for (const QString& p : targets) {
      entries.push_back(FileEngine::makeNativeEntry(p));
    }
  }
  m_engine->permanentDeleteEntries(std::move(entries));
}

void FilesApp::permanentDeleteSelected() {
  const std::vector<QString> sel = selectedPaths();
  if (sel.empty()) return;
  const bool inTrash = isTrashDir();
  std::vector<QString> targets;
  if (inTrash) {
    for (const QString& p : sel) {
      for (const auto& e : m_entries) {
        if (e.path == p && !e.trashUri.isEmpty()) {
          targets.push_back(e.trashUri);
          break;
        }
      }
    }
  } else {
    targets = sel;
  }
  if (targets.empty()) return;

  ConfirmDialogSpec spec;
  spec.title = targets.size() == 1 ? QStringLiteral("Delete Permanently?")
                                   : QStringLiteral("Delete %1 Items Permanently?").arg(targets.size());
  spec.message = targets.size() == 1
      ? QStringLiteral("“%1” will be deleted permanently and cannot be recovered.").arg(QFileInfo(sel[0]).fileName())
      : QStringLiteral("These %1 items will be deleted permanently and cannot be recovered.").arg(targets.size());
  spec.confirmLabel = QStringLiteral("Delete Permanently");
  spec.danger = true;
  spec.onConfirm = [this, targets, inTrash]() { executePermanentDelete(targets, inTrash); };
  showConfirmDialog(m_win, spec);
}

// Clipboard, Progress, Copy/Move/Paste, Duplicate, Symlinks
void FilesApp::copySelectedToClipboard(bool cut) {
  const std::vector<QString> sel = selectedPaths();
  if (sel.empty()) return;
  m_clipPaths.clear();
  QList<QUrl> urls;
  QByteArray gnomePayload = cut ? "cut" : "copy";
  for (const QString& p : sel) {
    m_clipPaths.insert(p);
    const QUrl u = QUrl::fromLocalFile(p);
    urls.append(u);
    gnomePayload.append('\n');
    gnomePayload.append(u.toEncoded());
  }
  m_clipCut = cut;
  if (auto* cb = QGuiApplication::clipboard()) {
    auto* md = new QMimeData();
    md->setUrls(urls);
    md->setData(QStringLiteral("x-special/gnome-copied-files"), gnomePayload);
    cb->setMimeData(md);
  }
  refreshAllViews();
  m_win->showToast(cut ? QStringLiteral("Cut %1 item(s)").arg(sel.size())
                       : QStringLiteral("Copied %1 item(s)").arg(sel.size()),
                   ToastTone::Neutral, 1800);
}

void FilesApp::copySelectedPathsToClipboard() {
  const auto sel = selectedPaths();
  QStringList lines;
  if (!sel.empty()) {
    for (const QString& p : sel) lines.append(p);
  } else if (!isVirtualDir(m_currentDir) && !m_currentDir.isEmpty()) {
    lines.append(m_currentDir);
  }
  if (lines.isEmpty()) return;
  if (auto* cb = QGuiApplication::clipboard()) cb->setText(lines.join(QLatin1Char('\n')));
  m_win->showToast(lines.size() == 1 ? QStringLiteral("Copied path")
                                     : QStringLiteral("Copied %1 paths").arg(lines.size()),
                   ToastTone::Neutral, 1600);
}

bool FilesApp::hasClipboardFiles() const {
  if (auto* cb = QGuiApplication::clipboard()) {
    if (const QMimeData* md = cb->mimeData()) {
      if (!md->data(QStringLiteral("x-special/gnome-copied-files")).isEmpty()) return true;
      if (md->hasUrls()) {
        for (const QUrl& u : md->urls()) {
          if (u.isLocalFile()) return true;
        }
      }
    }
  }
  return false;
}

bool FilesApp::pathExistsOrSymlink(const QString& p) {
  std::error_code ec;
  const QByteArray enc = QFile::encodeName(p);
  const auto st = std::filesystem::symlink_status(
      std::filesystem::path(std::string(enc.constData(), static_cast<std::size_t>(enc.size()))), ec);
  return !ec && std::filesystem::exists(st);
}

QString FilesApp::uniqueDestPath(const QString& dir, const QString& baseName, bool isCopy) {
  QString candidate = QDir(dir).filePath(baseName);
  if (!pathExistsOrSymlink(candidate)) return candidate;
  const int extOff = filenameExtensionOffset(baseName);
  const QString stem = baseName.left(extOff);
  const QString ext = baseName.mid(extOff);
  for (int n = 1; n < 9999; ++n) {
    const QString suffix = (n == 1 && isCopy) ? QStringLiteral(" (Copy)")
                                              : QStringLiteral(" (Copy %1)").arg(n);
    candidate = QDir(dir).filePath(stem + suffix + ext);
    if (!pathExistsOrSymlink(candidate)) return candidate;
  }
  return candidate;
}

void FilesApp::updateEngineProgress(bool active, bool pausable, bool paused, const QString& label, double fraction, int /*activeCount*/) {
  if (!m_opProgressBox || !m_opProgressLbl || !m_opProgressBar) return;
  if (!active) {
    m_opProgressBox->setVisibleInLayout(false);
    m_win->relayoutIfDirty(false);
    return;
  }
  m_opProgressLbl->setText(label);
  m_opProgressBar->setFraction(std::clamp(fraction, 0.05, 1.0));
  if (m_opPauseBtn) {
    m_opPauseBtn->setVisibleInLayout(pausable);
    m_opPauseBtn->setIcon(paused ? IconId::Play : IconId::Pause);
  }
  m_opProgressBox->setVisibleInLayout(true);
  m_win->relayoutIfDirty(false);
}

void FilesApp::cancelActiveTransfer() {
  if (m_engine) m_engine->cancelActive();
}

void FilesApp::togglePauseActiveTransfer() {
  if (m_engine) m_engine->togglePauseActive();
}

void FilesApp::pasteFromClipboard() {
  pasteIntoDir(m_currentDir);
}

void FilesApp::pasteIntoDir(const QString& destDir) {
  if (isVirtualDir(destDir) || destDir.isEmpty() || !QFileInfo(destDir).isDir()) return;
  std::vector<QString> sources;
  bool cut = false;
  if (auto* cb = QGuiApplication::clipboard()) {
    if (const QMimeData* md = cb->mimeData()) {
      const QByteArray gnome = md->data(QStringLiteral("x-special/gnome-copied-files"));
      if (!gnome.isEmpty()) {
        const QList<QByteArray> lines = gnome.split('\n');
        if (!lines.isEmpty()) cut = (lines[0].trimmed() == "cut");
        for (int i = 1; i < lines.size(); ++i) {
          const QString lp = QUrl(QString::fromUtf8(lines[i].trimmed())).toLocalFile();
          if (!lp.isEmpty()) sources.push_back(lp);
        }
      } else if (md->hasUrls()) {
        for (const QUrl& u : md->urls()) {
          if (u.isLocalFile()) sources.push_back(u.toLocalFile());
        }
        cut = m_clipCut && !m_clipPaths.empty();
      }
    }
  }
  if (sources.empty()) return;
  if (cut) {
    m_clipPaths.clear();
    m_clipCut = false;
    if (auto* cb = QGuiApplication::clipboard()) cb->clear();
    refreshAllViews();
  }
  transferPathsToDir(std::move(sources), destDir, cut);
}

void FilesApp::transferPathsToDir(std::vector<QString> sources, const QString& destDir, bool cut) {
  if (sources.empty() || isVirtualDir(destDir) || !QFileInfo(destDir).isDir() || !m_engine) return;
  invalidateFolderSizeCacheFor(destDir);
  m_engine->startTransfer(sources, destDir, cut);
}

void FilesApp::transferSelectedToSplitPane(bool move) {
  if (!m_splitPaneOpen || m_splitDir.isEmpty() || !QFileInfo(m_splitDir).isDir()) {
    m_win->showToast(QStringLiteral("Open Split View (F3) first"), ToastTone::Neutral, 2000);
    return;
  }
  const auto sel = selectedPaths();
  if (sel.empty()) return;
  transferPathsToDir(sel, m_splitDir, move);
}

void FilesApp::duplicateSelected() {
  if (isVirtualDir(m_currentDir) || m_currentDir.isEmpty()) return;
  const std::vector<QString> sel = selectedPaths();
  if (sel.empty()) return;
  transferPathsToDir(sel, m_currentDir, false);
}

void FilesApp::createLinkForSelected() {
  if (isVirtualDir(m_currentDir) || m_currentDir.isEmpty() || !m_engine) return;
  const auto sel = selectedPaths();
  if (sel.empty()) return;
  m_engine->createSymlinks(m_currentDir, sel);
}

void FilesApp::extractArchiveHere(const QString& archivePath) {
  if (archivePath.isEmpty() || !pathExistsOrSymlink(archivePath) || !m_engine) return;
  const QString parentDir = QFileInfo(archivePath).absolutePath();
  m_engine->extractArchive(archivePath, parentDir);
}

// Proof-Based Undo / Redo History
void FilesApp::undoLastAction() {
  if (m_engine) m_engine->undo();
}

void FilesApp::redoLastAction() {
  if (m_engine) m_engine->redo();
}

} // namespace lerp::files
