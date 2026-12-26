// Sidebar places, XDG bookmarks, GIO drives hotplug/mount/eject, and breadcrumbs.
#include "FilesApp.hpp"

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTextStream>
#include <QUrl>

#include <algorithm>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

QString userBookmarksFile() {
  const QString cfgHome = qEnvironmentVariableIsSet("XDG_CONFIG_HOME")
      ? qEnvironmentVariable("XDG_CONFIG_HOME")
      : (QDir::homePath() + QStringLiteral("/.config"));
  return cfgHome + QStringLiteral("/gtk-3.0/bookmarks");
}

std::vector<BookmarkEntry> loadUserBookmarks() {
  std::vector<BookmarkEntry> out;
  QFile f(userBookmarksFile());
  if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return out;
  std::set<QString> seen;
  QTextStream in(&f);
  while (!in.atEnd()) {
    const QString line = in.readLine().trimmed();
    if (line.isEmpty()) continue;
    const int sp = line.indexOf(QLatin1Char(' '));
    const QString uri = (sp > 0) ? line.left(sp) : line;
    const QString customLabel = (sp > 0) ? line.mid(sp + 1).trimmed() : QString();
    const QUrl u(uri);
    if (!u.isLocalFile()) continue;
    const QString path = QDir::cleanPath(u.toLocalFile());
    if (path.isEmpty() || !seen.insert(path).second) continue;
    const QString lbl = customLabel.isEmpty() ? lerp::files::formatFolderTitle(path) : customLabel;
    out.push_back({path, lbl});
  }
  return out;
}

void saveUserBookmarks(const std::vector<BookmarkEntry>& items) {
  const QString path = userBookmarksFile();
  QDir().mkpath(QFileInfo(path).absolutePath());
  QSaveFile sf(path);
  if (!sf.open(QIODevice::WriteOnly | QIODevice::Text)) return;
  QTextStream out(&sf);
  for (const auto& bm : items) {
    const QString uri = QString::fromUtf8(QUrl::fromLocalFile(bm.path).toEncoded());
    const QString defName = lerp::files::formatFolderTitle(bm.path);
    if (!bm.label.isEmpty() && bm.label != defName) {
      out << uri << ' ' << bm.label << '\n';
    } else {
      out << uri << '\n';
    }
  }
  sf.commit();
}

// Persistent XDG Bookmarks (~/.config/gtk-3.0/bookmarks)
bool FilesApp::isBookmarked(const QString& dirPath) const {
  const QString clean = QDir::cleanPath(dirPath);
  for (const auto& bm : m_bookmarks) {
    if (bm.path == clean) return true;
  }
  return false;
}

bool FilesApp::isFixedPlacePath(const QString& dirPath) const {
  const QString clean = QDir::cleanPath(dirPath);
  for (const auto& p : m_fixedPlacePaths) {
    if (!isVirtualDir(p) && QDir::cleanPath(p) == clean) return true;
  }
  return false;
}

void FilesApp::rebuildSidebar() {
  if (!m_sidebar) return;
  m_sidebar->clear();
  m_fixedPlacePaths.clear();

  const QString home = QDir::cleanPath(QDir::homePath());
  struct PlaceDef { QString label; QString path; IconId icon; };

  auto addPlaceItem = [this](const PlaceDef& pd) {
    const QString key = isVirtualDir(pd.path) ? pd.path : QDir::cleanPath(pd.path);
    m_fixedPlacePaths.push_back(pd.path);

    Sidebar::ItemSpec spec(key, pd.label, pd.icon);
    spec.onClick = [this, p = pd.path]() { navigateTo(p, true); };
    spec.onMiddleClick = [this, p = pd.path]() { openNewTab(p, false); };
    spec.onContextMenu = [this, p = pd.path](QPointF pos) {
      const bool isTr = (p == trashVirtualPath());
      const bool isRec = (p == recentVirtualPath());
      const bool isNet = (p == networkVirtualPath());
      std::vector<MenuItem> items;
      items.push_back({QStringLiteral("Open"), {}, IconId::Folder, false, false, true, false,
                       [this, p]() { navigateTo(p, true); }});
      items.push_back({QStringLiteral("Open in New Tab"), {}, IconId::Plus, false, false, true, false,
                       [this, p]() { openNewTab(p, true); }});
      if (!isTr && !isRec && !isNet) {
        items.push_back({QStringLiteral("Open in Split View"), {}, IconId::Columns2, false, false, true, false,
                         [this, p]() { openDirInSplitPane(p); }});
      }
      if (isTr) {
        items.push_back(MenuItem::makeSeparator());
        items.push_back({QStringLiteral("Empty Trash…"), {}, IconId::Trash, false, true, true, false,
                         [this]() { confirmEmptyTrash(); }});
      }
      showContextMenu(m_win, pos, items, 204.0);
    };
    if (pd.path == trashVirtualPath()) {
      spec.onDrop = [this](const QList<QUrl>& urls, Qt::DropAction) { handleDropToTrash(urls); };
      spec.canAcceptDrop = [](const QList<QUrl>& urls) { return !urls.isEmpty(); };
    } else if (pd.path != recentVirtualPath() && pd.path != networkVirtualPath()) {
      spec.onDrop = [this, p = pd.path](const QList<QUrl>& urls, Qt::DropAction act) { handleDroppedUrls(urls, p, act); };
      spec.canAcceptDrop = [this, p = pd.path](const QList<QUrl>& urls) { return canDropIntoDir(p, urls); };
    }
    m_sidebar->addItem(spec);
  };

  auto xdgDir = [&home](QStandardPaths::StandardLocation loc, const char* fallbackSub) -> QString {
    QString p = QStandardPaths::writableLocation(loc);
    if (p.isEmpty()) p = home + QString::fromLatin1(fallbackSub);
    p = QDir::cleanPath(p);
    if (p == home || !QFileInfo(p).isDir()) return {};
    return p;
  };

  addPlaceItem({QStringLiteral("Home"), home, IconId::Home});
  addPlaceItem({QStringLiteral("Recent"), recentVirtualPath(), IconId::History});

  const std::vector<PlaceDef> userDirs = {
      {QStringLiteral("Documents"), xdgDir(QStandardPaths::DocumentsLocation, "/Documents"), IconId::FileText},
      {QStringLiteral("Downloads"), xdgDir(QStandardPaths::DownloadLocation, "/Downloads"), IconId::Download},
      {QStringLiteral("Music"), xdgDir(QStandardPaths::MusicLocation, "/Music"), IconId::Music},
      {QStringLiteral("Pictures"), xdgDir(QStandardPaths::PicturesLocation, "/Pictures"), IconId::Wallpaper},
      {QStringLiteral("Videos"), xdgDir(QStandardPaths::MoviesLocation, "/Videos"), IconId::Video},
  };
  std::set<QString> seenUserDirs;
  for (const auto& pd : userDirs) {
    if (pd.path.isEmpty() || !seenUserDirs.insert(pd.path).second) continue;
    addPlaceItem(pd);
  }

  addPlaceItem({QStringLiteral("Network"), networkVirtualPath(), IconId::Globe});
  addPlaceItem({QStringLiteral("Trash"), trashVirtualPath(), IconId::Trash});

  // Custom user bookmarks (excluding dirs already pinned in Places)
  std::vector<BookmarkEntry> customBookmarks;
  for (const auto& bm : m_bookmarks) {
    if (!isFixedPlacePath(bm.path)) customBookmarks.push_back(bm);
  }
  if (!customBookmarks.empty()) {
    m_sidebar->addSection(QStringLiteral("Bookmarks"));
    for (const auto& bm : customBookmarks) {
      Sidebar::ItemSpec spec(QDir::cleanPath(bm.path), bm.label, IconId::Bookmark);
      spec.onClick = [this, p = bm.path]() {
        if (!QFileInfo(p).isDir()) {
          m_win->showToast(QStringLiteral("Bookmark target not found"), ToastTone::Warning, 2200);
          return;
        }
        navigateTo(p, true);
      };
      spec.onMiddleClick = [this, p = bm.path]() {
        if (!QFileInfo(p).isDir()) {
          m_win->showToast(QStringLiteral("Bookmark target not found"), ToastTone::Warning, 2200);
          return;
        }
        openNewTab(p, false);
      };
      spec.onContextMenu = [this, p = bm.path](QPointF pos) {
        showContextMenu(m_win, pos, {
            {QStringLiteral("Open"), {}, IconId::Folder, false, false, true, false,
             [this, p]() { navigateTo(p, true); }},
            {QStringLiteral("Open in New Tab"), {}, IconId::Plus, false, false, true, false,
             [this, p]() { openNewTab(p, true); }},
            MenuItem::makeSeparator(),
            {QStringLiteral("Remove Bookmark"), {}, IconId::Trash, false, true, true, false,
             [this, p]() { toggleBookmarkForPath(p); }},
        }, 196.0);
      };
      if (!isVirtualDir(bm.path)) {
        spec.onDrop = [this, p = bm.path](const QList<QUrl>& urls, Qt::DropAction act) { handleDroppedUrls(urls, p, act); };
        spec.canAcceptDrop = [this, p = bm.path](const QList<QUrl>& urls) { return canDropIntoDir(p, urls); };
      }
      m_sidebar->addItem(spec);
    }
  }

  // Mounted & removable drives (Locations)
  if (!m_drives.empty()) {
    m_sidebar->addSection(QStringLiteral("Locations"));
    std::unordered_map<std::string, int> mountedPerDrive;
    for (const auto& d : m_drives) {
      if (d.mounted && !d.driveKey.empty()) mountedPerDrive[d.driveKey]++;
    }
    for (const auto& d : m_drives) {
      const QString mountQ = QString::fromStdString(d.mountPath);
      const QString nameQ = QString::fromStdString(d.name);
      const std::string volId = d.id;
      const bool canSafelyRemove = (mountQ != QLatin1String("/")) && (d.canUnmount || d.canEject || d.canStop);
      const bool singlePartOnDrive = d.driveKey.empty() || mountedPerDrive[d.driveKey] <= 1;

      const QString itemId = (d.mounted && !mountQ.isEmpty())
          ? (isRemoteLocation(mountQ) ? mountQ : QDir::cleanPath(mountQ))
          : QStringLiteral("__unmounted:") + QString::fromStdString(volId);
      const IconId drvIcon = isRemoteLocation(mountQ)
          ? IconId::Globe
          : (d.removable ? IconId::HardDrive : IconId::Database);
      Sidebar::ItemSpec spec(itemId, nameQ, drvIcon,
                             d.mounted ? QString{} : QStringLiteral("Unmounted"));
      spec.onClick = [this, mountQ, volId, nameQ, mounted = d.mounted]() {
        if (mounted && !mountQ.isEmpty()) navigateTo(mountQ, true);
        else mountAndOpenDrive(volId, nameQ);
      };
      if (d.mounted && !mountQ.isEmpty()) {
        spec.onMiddleClick = [this, mountQ]() { openNewTab(mountQ, false); };
        spec.onDrop = [this, mountQ](const QList<QUrl>& urls, Qt::DropAction act) { handleDroppedUrls(urls, mountQ, act); };
        spec.canAcceptDrop = [this, mountQ](const QList<QUrl>& urls) { return canDropIntoDir(mountQ, urls); };
      }
      spec.onContextMenu = [this, d](QPointF pos) { openDriveMenu(d, pos); };
      if (d.mounted && canSafelyRemove) {
        const bool preferEject = singlePartOnDrive && (d.canEject || d.canStop);
        auto* ejectBtn = makeIconButton(IconId::Eject, [this, volId, nameQ, mountQ, preferEject]() {
          if (preferEject) ejectDrive(volId, nameQ, mountQ);
          else unmountDrive(volId, nameQ, mountQ);
        }, Tokens::ControlSize::Xs, 13.0, ButtonVariant::Ghost);
        ejectBtn->setRadius(Tokens::Radius::Sm);
        spec.trailing = ejectBtn;
      }
      m_sidebar->addItem(spec);
    }
  }

  syncPlaceHighlight();
  m_sidebar->syncContentGeometry();
}

void FilesApp::rebuildBookmarks() {
  m_bookmarks = loadUserBookmarks();
  rebuildSidebar();
  if (!m_currentDir.isEmpty()) {
    rebuildBreadcrumbs();
    rebuildTabs();
  }
  m_win->relayoutIfDirty(false);
}

void FilesApp::toggleBookmarkForPath(const QString& dirPath) {
  if (dirPath.isEmpty() || dirPath == recentVirtualPath() || !QFileInfo(dirPath).isDir()) return;
  const QString clean = QDir::cleanPath(dirPath);
  auto it = std::find_if(m_bookmarks.begin(), m_bookmarks.end(),
                         [&clean](const BookmarkEntry& b) { return b.path == clean; });
  if (it != m_bookmarks.end()) {
    m_bookmarks.erase(it);
    saveUserBookmarks(m_bookmarks);
    rebuildBookmarks();
    m_win->showToast(QStringLiteral("Removed from Bookmarks"), ToastTone::Neutral, 1800);
  } else {
    m_bookmarks.push_back({clean, lerp::files::formatFolderTitle(clean)});
    saveUserBookmarks(m_bookmarks);
    rebuildBookmarks();
    m_win->showToast(QStringLiteral("Added \"%1\" to Bookmarks").arg(lerp::files::formatFolderTitle(clean)),
                     ToastTone::Success, 2000);
  }
}

// Engine DriveMonitor Sync, Mount & Removal
void FilesApp::syncEngineDrivesToUi() {
  if (!m_engine) return;
  const auto& engDrives = m_engine->drives();
  std::vector<DriveInfo> out;
  out.reserve(engDrives.size());
  for (const auto& ed : engDrives) {
    DriveInfo d;
    d.id = ed.key;
    d.driveKey = ed.key;
    d.name = ed.label;
    d.mounted = ed.root.has_value();
    if (ed.root) d.mountPath = FileEngine::localPathFromLocation(*ed.root).toStdString();
    else if (ed.activation) d.mountPath = FileEngine::localPathFromLocation(*ed.activation).toStdString();
    d.removable = (ed.kind == luciole::DriveKind::Removable);
    d.canMount = !d.mounted;
    d.canUnmount = (ed.removal == luciole::DriveRemoval::Unmount);
    d.canEject = (ed.removal == luciole::DriveRemoval::Eject);
    d.canStop = (ed.removal == luciole::DriveRemoval::PowerOff);
    if (ed.usage) {
      d.bytesTotal = static_cast<std::int64_t>(ed.usage->size);
      d.bytesUsed = static_cast<std::int64_t>(ed.usage->used);
    }
    out.push_back(std::move(d));
  }
  applyDrives(out);
}

void FilesApp::populateDrivesAsync() {
  if (m_engine) {
    m_engine->refreshDriveUsage();
    syncEngineDrivesToUi();
  }
}

bool FilesApp::isPathUnderMount(const QString& path, const QString& mountPath) {
  if (mountPath.isEmpty() || mountPath == QLatin1String("/")) return false;
  const QString cp = QDir::cleanPath(path);
  const QString cm = QDir::cleanPath(mountPath);
  return cp == cm || cp.startsWith(cm + QLatin1Char('/'));
}

void FilesApp::evictTabsForMount(const QString& mountPath) {
  if (mountPath.isEmpty() || mountPath == QLatin1String("/")) return;
  const QString home = QDir::homePath();
  for (auto& tab : m_tabs) {
    if (isPathUnderMount(tab.dir, mountPath)) tab.dir = home;
  }
  if (isPathUnderMount(m_currentDir, mountPath)) {
    navigateTo(home, false);
  }
  if (m_splitPaneOpen && isPathUnderMount(m_splitDir, mountPath)) {
    loadSplitDir(home);
  }
  syncDirectoryWatcher();
}

void FilesApp::applyDrives(const std::vector<DriveInfo>& drives) {
  std::set<std::string> prevMounted;
  for (const auto& d : m_drives) {
    if (d.mounted && !d.mountPath.empty()) prevMounted.insert(d.mountPath);
  }
  std::set<std::string> nextMounted;
  for (const auto& d : drives) {
    if (d.mounted && !d.mountPath.empty()) nextMounted.insert(d.mountPath);
  }
  const bool mountsChanged = (prevMounted != nextMounted);

  m_drives = drives;

  // If the currently viewed local directory was on a device that was physically removed, fall back to Home.
  if (!m_currentDir.isEmpty() && !isVirtualDir(m_currentDir) && !isRemoteDir() && !QFileInfo(m_currentDir).isDir()) {
    navigateTo(QDir::homePath(), false);
  } else if (mountsChanged && m_dirSession) {
    // Recheck dangling symlink targets when drives mount or unmount.
    m_dirSession->recheckLinks();
  }

  rebuildSidebar();
  if (!m_currentDir.isEmpty()) {
    rebuildBreadcrumbs();
    rebuildTabs();
  }
  m_win->relayoutIfDirty(false);
}

void FilesApp::openDriveMenu(const DriveInfo& d, QPointF pos) {
  const QString mountQ = QString::fromStdString(d.mountPath);
  const QString nameQ = QString::fromStdString(d.name);
  const std::string volId = d.id;
  const bool isRoot = (mountQ == QLatin1String("/"));

  std::vector<MenuItem> items;
  if (d.mounted && !mountQ.isEmpty()) {
    items.push_back({QStringLiteral("Open"), {}, IconId::Folder, false, false, true, false,
                     [this, mountQ]() { navigateTo(mountQ, true); }});
    items.push_back({QStringLiteral("Open in New Tab"), {}, IconId::Plus, false, false, true, false,
                     [this, mountQ]() { openNewTab(mountQ, true); }});
    items.push_back({QStringLiteral("Open in Split View"), {}, IconId::Columns2, false, false, true, false,
                     [this, mountQ]() { openDirInSplitPane(mountQ); }});
  } else if (d.canMount) {
    items.push_back({QStringLiteral("Mount"), {}, IconId::HardDrive, false, false, true, false,
                     [this, volId, nameQ]() { mountAndOpenDrive(volId, nameQ); }});
  }

  if (!isRoot && (d.canUnmount || d.canEject || d.canStop)) {
    items.push_back(MenuItem::makeSeparator());
    if (d.mounted && d.canUnmount) {
      items.push_back({QStringLiteral("Unmount"), {}, IconId::Eject, false, false, true, false,
                       [this, volId, nameQ, mountQ]() { unmountDrive(volId, nameQ, mountQ); }});
    }
    if (d.canEject || d.canStop) {
      items.push_back({d.canStop ? QStringLiteral("Safely Remove Drive") : QStringLiteral("Eject"),
                       {}, IconId::Power, false, false, true, false,
                       [this, volId, nameQ, mountQ]() { ejectDrive(volId, nameQ, mountQ); }});
    }
  }

  items.push_back(MenuItem::makeSeparator());
  items.push_back({QStringLiteral("Properties"), {}, IconId::Info, false, false, true, false,
                   [this, d]() { showDriveProperties(d); }});
  showContextMenu(m_win, pos, items, 210.0);
}

VolumeOpCallbacks FilesApp::makeVolumeCallbacks() {
  return makeVolumeOpCallbacks(m_disp, [](FilesApp* s) { return s->m_win; });
}

void FilesApp::mountAndOpenDrive(const std::string& volId, const QString& name) {
  if (!m_engine) return;
  m_win->showToast(name.isEmpty() ? QStringLiteral("Mounting device…")
                                  : QStringLiteral("Mounting “%1”…").arg(name),
                   ToastTone::Neutral, 1800);
  auto disp = m_disp;
  m_engine->mountDrive(volId, [disp, name](bool ok, QString mountedLoc, QString err) {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FilesApp* self = disp->owner.data();
    self->syncEngineDrivesToUi();
    if (ok && !mountedLoc.isEmpty()) {
      self->navigateTo(mountedLoc, true);
    } else if (!err.isEmpty()) {
      self->m_win->showToast(QStringLiteral("Mount failed: %1").arg(err), ToastTone::Danger, 3800);
    }
  });
}

void FilesApp::unmountDrive(const std::string& volId, const QString& name, const QString& mountPath) {
  ejectDrive(volId, name, mountPath);
}

void FilesApp::ejectDrive(const std::string& volId, const QString& name, const QString& mountPath) {
  if (!m_engine) return;
  if (!mountPath.isEmpty() && !isRemoteLocation(mountPath) && m_engine->cleanupPendingOnMount(mountPath)) {
    m_win->showToast(QStringLiteral("Lerp Files is still releasing files on “%1”. Try again.").arg(name),
                     ToastTone::Warning, 3400);
    return;
  }
  // Cancel background scans & release watches/tabs touching this mount before removing.
  m_async->scanGen.fetch_add(1, std::memory_order_release);
  m_async->searchGen.fetch_add(1, std::memory_order_release);
  if (m_recursiveSearch) m_recursiveSearch->cancel();
  ThumbnailPool::instance().cancelFor(this);
  if (!mountPath.isEmpty() && (isPathUnderMount(m_currentDir, mountPath) || m_currentDir == mountPath)) {
    evictTabsForMount(mountPath);
  }
  m_win->showToast(QStringLiteral("Safely removing “%1”…").arg(name), ToastTone::Neutral, 2000);
  auto disp = m_disp;
  m_engine->removeDrive(volId, [disp, name, mountPath](luciole::DriveRemoveResult res) {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FilesApp* self = disp->owner.data();
    if (res.error.empty() && !res.busy && !res.cancelled) {
      if (!mountPath.isEmpty()) self->evictTabsForMount(mountPath);
      self->m_win->showToast(QStringLiteral("“%1” can now be safely unplugged").arg(name),
                             ToastTone::Success, 3400);
    } else if (res.busy) {
      QStringList procs;
      for (const auto& b : res.blockers) {
        procs.append(b.name.empty() ? QStringLiteral("PID %1").arg(b.pid)
                                    : QStringLiteral("%1 (PID %2)").arg(QString::fromStdString(b.name)).arg(b.pid));
      }
      const QString msg = procs.isEmpty()
          ? QStringLiteral("“%1” is currently in use by another application.").arg(name)
          : QStringLiteral("“%1” is in use by: %2").arg(name, procs.join(QStringLiteral(", ")));
      self->m_win->showToast(msg, ToastTone::Warning, 4800);
    } else if (!res.cancelled && !res.error.empty()) {
      self->m_win->showToast(QStringLiteral("Cannot remove “%1”: %2").arg(name, QString::fromStdString(res.error)),
                             ToastTone::Danger, 4600);
    }
    self->syncEngineDrivesToUi();
  });
}

// Native BreadcrumbBar (Home / Downloads, supports middle-click, menus & drops)
const DriveInfo* FilesApp::findEnclosingMount(const QString& dir) const {
  if (dir.isEmpty() || isVirtualDir(dir)) return nullptr;
  return lerp::files::findEnclosingMount(dir, m_drives);
}

void FilesApp::rebuildBreadcrumbs() {
  std::vector<PathCrumb> rawCrumbs;
  if (m_currentDir == recentVirtualPath()) {
    rawCrumbs.push_back({QStringLiteral("Recent"), recentVirtualPath(), IconId::Clock});
  } else if (isNetworkDir()) {
    rawCrumbs.push_back({QStringLiteral("Network"), networkVirtualPath(), IconId::Globe});
  } else if (isTrashDir()) {
    rawCrumbs.push_back({QStringLiteral("Trash"), trashVirtualPath(), IconId::Trash});
  } else if (isRemoteDir()) {
    std::vector<std::pair<QString, QString>> chain;
    luciole::Location cur = FileEngine::locationFromPathOrUri(m_currentDir);
    for (int guard = 0; guard < 16; ++guard) {
      const QString u = FileEngine::localPathFromLocation(cur);
      const QString lbl = cur.displayName() ? QString::fromStdString(*cur.displayName()) : u;
      chain.emplace_back(lbl, u);
      auto par = cur.parent();
      if (!par || *par == cur) break;
      cur = std::move(*par);
    }
    std::reverse(chain.begin(), chain.end());
    for (std::size_t i = 0; i < chain.size(); ++i) {
      rawCrumbs.push_back({chain[i].first, chain[i].second, i == 0 ? IconId::Globe : IconId::None});
    }
  } else {
    rawCrumbs = buildPathBreadcrumbs(m_currentDir, m_drives);
  }

  // Truncate deeply nested paths (keep root + … + last 4 segments) so breadcrumbs never clip toolbar buttons.
  std::vector<PathCrumb> visible;
  if (rawCrumbs.size() > 5) {
    visible.push_back(rawCrumbs.front());
    visible.push_back({QStringLiteral("…"), rawCrumbs[rawCrumbs.size() - 5].path, IconId::None});
    for (std::size_t i = rawCrumbs.size() - 4; i < rawCrumbs.size(); ++i) visible.push_back(rawCrumbs[i]);
  } else {
    visible = std::move(rawCrumbs);
  }

  std::vector<BreadcrumbBar::Crumb> crumbs;
  crumbs.reserve(visible.size());
  for (const auto& vc : visible) {
    const QString segPath = vc.path;
    BreadcrumbBar::Crumb c(segPath, vc.label, vc.icon);
    c.onMiddleClick = [this, segPath]() { openNewTab(segPath, false); };
    c.onContextMenu = [this, segPath](QPointF pos) {
      const bool real = !isVirtualDir(segPath);
      showContextMenu(m_win, pos, {
          {QStringLiteral("Open in New Tab"), {}, IconId::Plus, false, false, true, false,
           [this, segPath]() { openNewTab(segPath, true); }},
          {QStringLiteral("Open in Split View"), {}, IconId::Columns2, false, false, real, false,
           [this, segPath]() { openDirInSplitPane(segPath); }},
          MenuItem::makeSeparator(),
          {QStringLiteral("Copy Path"), {}, IconId::Copy, false, false, real, false,
           [this, segPath]() {
             if (auto* cb = QGuiApplication::clipboard()) cb->setText(segPath);
             m_win->showToast(QStringLiteral("Copied path"), ToastTone::Neutral, 1600);
           }},
          {QStringLiteral("Properties"), {}, IconId::Info, false, false, real, false,
           [this, segPath]() {
             showPropertiesForPath(segPath, QStringLiteral("Folder"), QStringLiteral("inode/directory"), QStringLiteral("—"));
           }},
      }, 196.0);
    };
    if (!isVirtualDir(segPath)) {
      c.onDrop = [this, segPath](const QList<QUrl>& urls, Qt::DropAction act) { handleDroppedUrls(urls, segPath, act); };
      c.canAcceptDrop = [this, segPath](const QList<QUrl>& urls) { return canDropIntoDir(segPath, urls); };
    }
    crumbs.push_back(std::move(c));
  }
  m_crumbSegs->setCrumbs(crumbs);
  m_win->relayoutIfDirty(false);
}

void FilesApp::toggleSidebar() {
  const bool next = !m_split->isFirstVisible();
  m_split->setFirstVisible(next);
  m_sidebarBtn->setActive(next);
}

void FilesApp::syncPlaceHighlight() {
  if (!m_sidebar) return;
  const QString key = (isVirtualDir(m_currentDir) || isRemoteDir()) ? m_currentDir : QDir::cleanPath(m_currentDir);
  m_sidebar->setSelectedId(key, /*notify=*/false);
}

} // namespace lerp::files
