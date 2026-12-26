// File manager application (tabs, Places/GIO sidebar, list/grid/column views, split and preview panes).
#include "FilesApp.hpp"
#include "lerp/kit/AppEntry.hpp"
#include "lerp/kit/UI.hpp"

#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QMouseEvent>
#include <QProcess>
#include <QSaveFile>
#include <QUrl>

#include <sys/statvfs.h>

#include <algorithm>
#include <cmath>
#include <thread>
#include <utility>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::files {

FilesApp::FilesApp(int argc, char* argv[], bool pluginMode)
    : m_pluginMode(pluginMode)
    , m_disp(std::make_shared<UiDispatcher<FilesApp>>(this))
    , m_async(std::make_shared<AsyncState>()) {
  WindowConfig cfg;
  cfg.title = QStringLiteral("Files");
  cfg.appId = QStringLiteral("org.lerp.Files");
  cfg.width = 1100;
  cfg.height = 740;
  cfg.minWidth = 760;
  cfg.minHeight = 480;
  cfg.showHeader = false; // Full-height frosted Sidebar owns the left column from y=0 to bottom
  cfg.frameBgRole = ColorRole::Transparent; // Lets hyprlerp Kawase-blur shine through the frosted sidebar
  m_win = new Window(cfg);
  if (m_pluginMode) setParent(m_win);
  m_win->installEventFilter(this);

  connect(&Theme::instance(), &Theme::changed, this, [this]() {
    IconThemeCache::instance().reloadIfThemeChanged();
    syncPlaceHighlight();
    rebuildTabs();
    refreshAllViews();
    updatePreviewPane();
  });

  loadPreferences();
  buildUi();
  installShortcuts();

  // Initialize headless C++23 file operations engine (atomic staging, CoW/paced transfers,
  // multi-job queue, proof-based Undo/Redo, libarchive, libacl, DriveMonitor, LocationMount).
  FileEngineCallbacks engCb;
  engCb.onProgress = [this](bool active, bool pausable, bool paused, QString label, double frac, int activeCount) {
    updateEngineProgress(active, pausable, paused, label, frac, activeCount);
  };
  engCb.onJobsChanged = [this]() {
    if (m_refreshOpsSheet) m_refreshOpsSheet();
  };
  engCb.onDrivesChanged = [this]() {
    syncEngineDrivesToUi();
  };
  engCb.onConflict = [this](luciole::TransferConflict conflict, bool allowReplace,
                            std::function<void(luciole::TransferConflictChoice, bool)> resolve) {
    showEngineConflictDialog(conflict, allowReplace, std::move(resolve));
  };
  engCb.onPasswordRequest = [this](luciole::ArchivePasswordRequest req,
                                   std::function<void(std::optional<QString>)> resolve) {
    showArchivePasswordDialog(req, std::move(resolve));
  };
  engCb.onArchiveLinkRequest = [this](std::shared_ptr<const luciole::ArchiveLinkRequest> req,
                                      std::function<void(std::optional<luciole::ArchiveLinkChoice>)> resolve) {
    showArchiveLinkReviewDialog(req, std::move(resolve));
  };
  engCb.onMountPrompt = [this](MountPromptView prompt,
                               std::function<void(std::optional<MountAnswerInput>)> resolve) {
    showMountPromptDialog(prompt, std::move(resolve));
  };
  engCb.onToast = [this](QString msg, EngineToastTone tone, int durationMs, QString actionLabel,
                         std::function<void()> actionCb) {
    ToastTone tt = ToastTone::Neutral;
    if (tone == EngineToastTone::Success) tt = ToastTone::Success;
    else if (tone == EngineToastTone::Warning) tt = ToastTone::Warning;
    else if (tone == EngineToastTone::Danger) tt = ToastTone::Danger;
    if (!actionLabel.isEmpty() && actionCb) {
      m_win->showToast(msg, tt, durationMs, actionLabel, std::move(actionCb));
    } else {
      m_win->showToast(msg, tt, durationMs);
    }
  };
  engCb.onReloadNeeded = [this](QString selectPath) {
    invalidateFolderSizeCacheFor(m_currentDir);
    if (!selectPath.isEmpty() && !isRemoteDir() && !isVirtualDir(m_currentDir) &&
        QDir::cleanPath(QFileInfo(selectPath).absolutePath()) == QDir::cleanPath(m_currentDir)) {
      m_pendingSelectPath = selectPath;
    }
    reloadDir();
    if (m_splitPaneOpen && !m_splitDir.isEmpty()) loadSplitDir(m_splitDir);
    updateFreeSpaceBar();
    if (m_engine) m_engine->refreshDriveUsage(luciole::DriveUsageScope::Local);
  };
  engCb.onTrashlessFallback = [this](std::vector<luciole::DirectoryEntry> candidates, QString errMsg) {
    if (candidates.empty()) return;
    ConfirmDialogSpec spec;
    spec.title = QStringLiteral("Cannot Move to Trash");
    spec.message = QStringLiteral("%1\n\nDo you want to delete %2 permanently instead?")
                       .arg(errMsg.isEmpty() ? QStringLiteral("This device does not support Trash.") : errMsg,
                            candidates.size() == 1
                                ? QStringLiteral("“%1”").arg(QString::fromStdString(candidates[0].displayName()))
                                : QStringLiteral("%1 items").arg(candidates.size()));
    spec.confirmLabel = QStringLiteral("Delete Permanently");
    spec.danger = true;
    spec.onConfirm = [this, candidates = std::move(candidates)]() mutable {
      if (m_engine) m_engine->permanentDeleteEntries(std::move(candidates));
    };
    showConfirmDialog(m_win, spec);
  };
  m_engine = std::make_unique<FileEngine>(std::move(engCb));

  m_thumbScheduler.init(this, [this]() { refreshAllViews(); });

  // Engine DirectorySession (fast readdir+statx, live GFileMonitor, GVFS remotes, Trash, Recent)
  m_dirSession = std::make_unique<luciole::DirectorySession>();
  updateCataloguePolicy();
  m_dirSession->setChangedCallback([this]() {
    if (!m_dirSession) return;
    const auto& snap = m_dirSession->snapshot();
    if (snap.status == luciole::DirectoryStatus::Error) {
      if (snap.error && snap.error->kind == luciole::FileErrorKind::NotMounted && !m_mountRetryInFlight) {
        mountEngineLocationAndOpen(m_currentDir);
        return;
      }
      if (snap.error && !snap.error->message.empty()) {
        m_win->showToast(QString::fromStdString(snap.error->message), ToastTone::Warning, 3400);
      }
      return;
    }
    if (snap.status != luciole::DirectoryStatus::Ready && !snap.incrementalResults) return;
    if (m_searchBarOpen && !m_filterQuery.isEmpty()) {
      m_deferredDirReload = true;
      return;
    }

    if (m_snapTracker.isCatalogueFactUpdate(snap)) {
      m_snapTracker.metadataLoading = snap.metadataLoading;
      patchCatalogueFacts(snap);
      return;
    }
    if (m_snapTracker.isMetadataOnlyUpdate(snap)) {
      m_snapTracker.metadataLoading = snap.metadataLoading;
      return;
    }

    m_snapTracker.metadataLoading = snap.metadataLoading;
    scheduleDirectoryProjection(snap);
  });

  // Engine NetworkListing (native WS-Discovery + DNS-SD)
  m_networkListing = std::make_unique<luciole::NetworkListing>();
  m_networkListing->setChangedCallback([this]() {
    if (!m_networkListing || !isNetworkDir()) return;
    const auto& snap = m_networkListing->snapshot();
    QVector<FileEntry> entries;
    entries.reserve(static_cast<qsizetype>(snap.entries.size()));
    for (const auto& de : snap.entries) entries.append(FileEngine::toFileEntry(de));
    m_entries = std::move(entries);
    m_baseEntries = m_entries;
    rebuildPathIndex();
    applyFilterAndSort();
    if (snap.warning && !snap.warning->message.empty()) {
      m_win->showToast(QString::fromStdString(snap.warning->message), ToastTone::Warning, 3400);
    }
  });

  // Engine RecursiveSearch (works on local & remote GVFS locations!)
  m_recursiveSearch = std::make_unique<luciole::RecursiveSearch>();
  m_recursiveSearch->setChangedCallback([this]() {
    if (!m_recursiveSearch || !m_searchBarOpen || m_filterQuery.size() < 2) return;
    const auto& snap = m_recursiveSearch->snapshot();
    if (snap.status != luciole::DirectoryStatus::Ready && !snap.incrementalResults) return;
    QVector<FileEntry> merged = m_baseEntries;
    std::unordered_set<QString> seen;
    seen.reserve(static_cast<std::size_t>(merged.size()) + snap.entries.size());
    for (const auto& e : merged) seen.insert(e.path);
    const QVector<FileEntry> hits = FileEngine::toFileEntries(snap.entries, m_showHidden);
    for (const auto& h : hits) {
      if (seen.insert(h.path).second) merged.append(h);
    }
    m_entries = std::move(merged);
    rebuildPathIndex();
    applyFilterAndSort();
  });

  // Live directory watcher (auto-refresh on external downloads, terminal edits, etc.)
  m_dirWatcher = new QFileSystemWatcher(this);
  m_dirReloadTimer = new QTimer(this);
  m_dirReloadTimer->setSingleShot(true);
  m_dirReloadTimer->setInterval(140);
  connect(m_dirReloadTimer, &QTimer::timeout, this, [this]() {
    if (!m_currentDir.isEmpty() && m_currentDir != recentVirtualPath()) {
      if (!QFileInfo(m_currentDir).isDir()) {
        navigateTo(QDir::homePath(), false);
      } else if (m_searchBarOpen && !m_filterQuery.isEmpty()) {
        m_deferredDirReload = true;
      } else {
        reloadDir();
      }
    }
    if (m_splitPaneOpen && !m_splitDir.isEmpty()) {
      if (!QFileInfo(m_splitDir).isDir()) loadSplitDir(QDir::homePath());
      else loadSplitDir(m_splitDir);
    }
  });
  connect(m_dirWatcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString&) {
    if (m_dirReloadTimer) m_dirReloadTimer->start();
  });

  QString startDir = QDir::homePath();
  for (int i = 1; i < argc; ++i) {
    if (!argv[i] || argv[i][0] == '\0' || argv[i][0] == '-') continue;
    QString p = QString::fromLocal8Bit(argv[i]);
    if (p == QLatin1String("trash:") || p == QLatin1String("trash:///") || p == trashVirtualPath() ||
        QDir::cleanPath(p) == QDir::cleanPath(trashFilesDir())) {
      startDir = trashVirtualPath();
      break;
    }
    if (p == QLatin1String("network:") || p == QLatin1String("network:///") || p == networkVirtualPath()) {
      startDir = networkVirtualPath();
      break;
    }
    if (FileEngine::isUriLocation(p) && !p.startsWith(QLatin1String("file://"))) {
      startDir = p;
      break;
    }
    if (p.startsWith(QStringLiteral("file://"))) p = QUrl(p).toLocalFile();
    QFileInfo fi(p);
    if (fi.isDir()) {
      startDir = fi.absoluteFilePath();
      break;
    } else if (fi.exists()) {
      m_pendingSelectPath = fi.absoluteFilePath();
      startDir = fi.absolutePath();
      break;
    }
  }

  rebuildBookmarks();
  openNewTab(startDir, true);
  applyInitialViewState();
  m_win->relayoutIfDirty(true);

  // Start DriveMonitor and D-Bus registration right after first frame so cold start stays instant.
  QTimer::singleShot(0, this, [this]() {
    if (m_engine) {
      m_engine->startDriveMonitor();
      syncEngineDrivesToUi();
    }
    if (!m_dbusService) {
      m_dbusService = std::make_unique<FileManagerDbus>([this](FileManagerDbusRequest req) {
        handleFileManagerDbusRequest(std::move(req));
      });
    }
  });
}

FilesApp::~FilesApp() {
  savePreferences();
  m_refreshOpsSheet = {};
  if (m_dbusService) {
    m_dbusService->release();
    m_dbusService.reset();
  }
  if (m_recursiveSearch) {
    m_recursiveSearch->setChangedCallback({});
    m_recursiveSearch->cancel();
  }
  if (m_networkListing) m_networkListing->setChangedCallback({});
  if (m_dirSession) {
    m_dirSession->setChangedCallback({});
    m_dirSession->cancel();
  }
  if (m_engine) m_engine->shutdown();
  m_thumbScheduler.reset();
  m_disp->shutdown();
  m_async->scanGen.fetch_add(1, std::memory_order_release);
  m_async->folderSizeGen.fetch_add(1, std::memory_order_release);
  m_async->projectionGen.fetch_add(1, std::memory_order_release);
  m_async->splitScanGen.fetch_add(1, std::memory_order_release);
  m_async->previewGen.fetch_add(1, std::memory_order_release);
  m_async->drivesGen.fetch_add(1, std::memory_order_release);
  m_async->searchGen.fetch_add(1, std::memory_order_release);
  m_async->freeSpaceGen.fetch_add(1, std::memory_order_release);
  if (!m_pluginMode) {
    delete m_win;
    m_win = nullptr;
  }
}

bool FilesApp::eventFilter(QObject* watched, QEvent* ev) {
  if (watched == m_win && ev && ev->type() == QEvent::MouseButtonPress) {
    auto* me = static_cast<QMouseEvent*>(ev);
    if (me->button() == Qt::BackButton) {
      goBack();
      return true;
    }
    if (me->button() == Qt::ForwardButton) {
      goForward();
      return true;
    }
  }
  return QObject::eventFilter(watched, ev);
}

void FilesApp::installShortcuts() {
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+T")), [this]() {
    openNewTab(m_currentDir.isEmpty() || m_currentDir == recentVirtualPath() ? QDir::homePath() : m_currentDir, true);
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+T")), [this]() { reopenClosedTab(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+W")), [this]() { closeTab(m_activeTab); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Q")), [this]() { m_win->close(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Tab")), [this]() { cycleTab(1); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+Tab")), [this]() { cycleTab(-1); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+PgDown")), [this]() { cycleTab(1); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+PgUp")), [this]() { cycleTab(-1); });
  for (int n = 1; n <= 9; ++n) {
    m_win->addShortcut(QKeySequence(QStringLiteral("Alt+%1").arg(n)), [this, n]() {
      if (n - 1 < static_cast<int>(m_tabs.size())) switchToTab(n - 1);
    });
  }
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+1")), [this]() { setViewMode(ViewMode::List); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+2")), [this]() { setViewMode(ViewMode::Grid); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+3")), [this]() { setViewMode(ViewMode::Columns); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl++")), [this]() { stepZoom(0.15); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+=")), [this]() { stepZoom(0.15); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+-")), [this]() { stepZoom(-0.15); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+0")), [this]() { setZoom(1.0); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+H")), [this]() { toggleHidden(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+F")), [this]() { openSearchBar({}, true); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+K")), [this]() { openSearchBar({}, true); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+L")), [this]() { openPathBar(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+N")), [this]() { openNewWindow(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+N")), [this]() { promptNewFolder(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+D")), [this]() { toggleBookmarkForPath(m_currentDir); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+A")), [this]() { selectAllFiltered(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+A")), [this]() { invertSelection(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+I")), [this]() { invertSelection(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+C")), [this]() { copySelectedToClipboard(false); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+C")), [this]() { copySelectedPathsToClipboard(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+X")), [this]() { copySelectedToClipboard(true); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+V")), [this]() { pasteFromClipboard(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+M")), [this]() { createLinkForSelected(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Z")), [this]() { undoLastAction(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+Z")), [this]() { redoLastAction(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Y")), [this]() { redoLastAction(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+I")), [this]() { showPropertiesSelected(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Return")), [this]() { showPropertiesSelected(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Enter")), [this]() { showPropertiesSelected(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Alt+O")), [this]() { openContainingFolderForSelected(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+.")), [this]() { openTerminalHere(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F4), [this]() { openTerminalHere(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+R")), [this]() { reloadDir(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F1), [this]() { showShortcuts(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+?")), [this]() { showShortcuts(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F2), [this]() { promptRenameSelected(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F3), [this]() { toggleSplitPane(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Shift+F5")), [this]() { transferSelectedToSplitPane(false); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Shift+F6")), [this]() { transferSelectedToSplitPane(true); });
  m_win->addShortcut(QKeySequence(Qt::Key_F5), [this]() { reloadDir(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F8), [this]() { togglePreview(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F9), [this]() { toggleSidebar(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F10), [this]() { openCurrentFolderMenu(); });
  m_win->addShortcut(QKeySequence(Qt::Key_Backspace), [this]() { goUp(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Left")), [this]() { goBack(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Right")), [this]() { goForward(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Up")), [this]() { goUp(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Home")), [this]() { navigateTo(QDir::homePath(), true); });
  m_win->addShortcut(QKeySequence(Qt::Key_Delete), [this]() { trashSelected(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Shift+Del")), [this]() { permanentDeleteSelected(); });

  // Keyboard navigation & type-to-search.
  m_win->setKeyHandler([this](int key, Qt::KeyboardModifiers mods, const QString& text) -> bool {
    return handleViewKeyPress(key, mods, text);
  });

  // Ctrl+Wheel zoom (steps icon/row size without scrolling the viewport).
  m_win->setWheelHandler([this](const QPoint& angleDelta, Qt::KeyboardModifiers mods, const QPointF&) -> bool {
    if (!(mods & Qt::ControlModifier)) return false;
    const int dy = angleDelta.y();
    if (dy == 0) return false;
    m_wheelZoomAccum += dy;
    constexpr int kStep = 120;
    if (std::abs(m_wheelZoomAccum) >= kStep) {
      const int steps = m_wheelZoomAccum / kStep;
      m_wheelZoomAccum %= kStep;
      stepZoom(0.15 * static_cast<double>(steps));
    }
    return true;
  });
}

void FilesApp::buildUi() {
  // Full-Height SplitView: Unified Frosted Sidebar (y=0) | Opaque Right Pane
  m_split = new SplitView(FlexDirection::Row);
  m_win->contentRoot()->addChild(m_split, 1.0);

  // Left Places & Drives Sidebar (shared lerp::kit::Sidebar from y=0)
  ui::Sidebar()
      .frosted(true)
      .selectionStyle(SidebarSelectionStyle::Neutral)
      .titleHeader(m_win, QStringLiteral("Files"))
      .ref(m_sidebar);

  rebuildSidebar();

  // Right Pane (opaque WindowBg from y=0): CSD Toolbar + Auto Tab Bar + Workspace
  m_sidebarBtn = makeIconButton(IconId::PanelLeft, [this]() { toggleSidebar(); }, T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  m_sidebarBtn->setRadius(T::Radius::Md);
  m_sidebarBtn->setActive(true);

  m_backBtn = makeIconButton(IconId::ArrowLeft, [this]() { goBack(); }, T::ControlSize::Sm, 15.0);
  m_fwdBtn = makeIconButton(IconId::ArrowRight, [this]() { goForward(); }, T::ControlSize::Sm, 15.0);
  m_upBtn = makeIconButton(IconId::ArrowUp, [this]() { goUp(); }, T::ControlSize::Sm, 15.0);

  // 3 Navigation Arrows: Back, Forward, Up (leave directory)
  FlexItem* navArrows = ui::HStack()
      .align(FlexAlign::Center)
      .spacing(T::Space::Xxs)
      .children(m_backBtn, m_fwdBtn, m_upBtn);

  m_pathMenuBtn = makeIconButton(IconId::MoreHorizontal, [this]() { openCurrentFolderMenu(); }, T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  m_pathMenuBtn->setRadius(T::Radius::concentric(T::Radius::Lg, T::Space::Xxs));
  m_pathMenuBtn->setFixedWidth(T::ControlSize::Sm + T::Space::Xxs);

  m_searchToggleBtn = makeIconButton(IconId::Search, [this]() {
    if (m_searchBarOpen) clearSearchPreservingSelection();
    else openSearchBar({}, true);
  }, T::ControlSize::Sm, 15.0);

  constexpr qreal kViewSegR = T::Radius::concentric(T::Radius::Lg, T::Space::Xxs);
  m_viewToggleBtn = makeIconButton(IconId::Grid, [this]() {
    setViewMode(m_viewMode == ViewMode::Grid ? ViewMode::List : ViewMode::Grid);
  }, T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  m_viewToggleBtn->setRadius(kViewSegR);
  m_viewToggleBtn->setFixedWidth(T::ControlSize::Sm);

  m_viewMenuBtn = makeIconButton(IconId::ChevD, [this]() { openViewOptionsPopover(); }, T::ControlSize::Sm, 13.0, ButtonVariant::Ghost);
  m_viewMenuBtn->setRadius(kViewSegR);
  m_viewMenuBtn->setFixedWidth(T::Space::Xl + T::Space::Xxs);

  m_menuBtn = makeIconButton(IconId::MoreVertical, [this]() { openOverflowMenu(); }, T::ControlSize::Sm, 15.0);

  // Right Action Group: mirrors left navArrows (T::Space::Xxs internal spacing, T::Space::Sm outer separation)
  FlexItem* rightActions = ui::HStack()
      .align(FlexAlign::Center)
      .spacing(T::Space::Xxs)
      .children(
          m_searchToggleBtn,
          // Unified View Toggle + View/Sort Options Pill: [ View Toggle | ▾ ]
          ui::HStack()
              .ref(m_viewSplitPill)
              .bg(ColorRole::Transparent, T::Radius::Lg)
              .hover(ColorRole::Surface)
              .padding(T::Space::Xxs, T::Space::Xxs)
              .spacing(T::Space::None)
              .align(FlexAlign::Center)
              .fixedHeight(T::ControlSize::Md)
              .children(
                  m_viewToggleBtn,
                  ui::Divider(true)
                      .color(ColorRole::BorderStrong)
                      .height(T::Space::Lg),
                  m_viewMenuBtn),
          m_menuBtn);

  m_opPauseBtn = makeIconButton(IconId::Pause, [this]() { togglePauseActiveTransfer(); }, T::Space::Xl, 11.0, ButtonVariant::Ghost);
  m_opPauseBtn->setRadius(T::Radius::Sm);
  m_opPauseBtn->setVisibleInLayout(false);

  Button* cancelOpBtn = makeIconButton(IconId::X, [this]() { cancelActiveTransfer(); }, T::Space::Xl, 11.0, ButtonVariant::Ghost);
  cancelOpBtn->setRadius(T::Radius::Sm);

  FlexItem* mainCanvas = ui::VStack()
      .also([this](FlexItem* f) {
        f->setOnDrop(
            [this](const QList<QUrl>& urls, Qt::DropAction act) {
              if (isTrashDir()) handleDropToTrash(urls);
              else handleDroppedUrls(urls, m_currentDir, act);
            },
            [this](const QList<QUrl>& urls) {
              if (isTrashDir()) return !urls.isEmpty();
              return canDropIntoDir(m_currentDir, urls);
            });
      })
      .children(
          // Native InlineMessage Trash Banner (revealed automatically when browsing Trash)
          ui::VStack()
              .padding(T::Space::None, T::Space::Md)
              .children(
                  ui::InlineMessage()
                      .ref(m_trashBanner)
                      .tone(MessageTone::Info)
                      .icon(IconId::Trash)
                      .title(QStringLiteral("Trash"))
                      .text(QStringLiteral("Items can be restored or permanently deleted."))
                      .action(QStringLiteral("Restore Selected"), [this]() { restoreSelectedFromTrash(); })
                      .action(QStringLiteral("Empty Trash…"), [this]() { confirmEmptyTrash(); })
                      .visible(false)));

  buildMainViews(mainCanvas);

  // Status Bar: [Left: item/selection summary] [Center: Transfer progress + Cancel] [Right: Free space bar]
  mainCanvas->addChild(
      ui::HStack()
          .padding(T::Space::Xs, T::Space::Md + T::Space::Xxs)
          .spacing(T::Space::Md)
          .align(FlexAlign::Center)
          .fixedHeight(T::ControlSize::Footer)
          .children(
              ui::Text()
                  .ref(m_statusLbl)
                  .fontSize(T::Type::Caption)
                  .color(ColorRole::TextMuted)
                  .elide(TextElide::Right)
                  .grow(1.0),
              // Inline Non-Blocking Transfer Progress Bar (click to open full Operations sheet)
              ui::HStack()
                  .ref(m_opProgressBox)
                  .spacing(T::Space::Sm)
                  .padding(T::Space::Xxs, T::Space::Sm)
                  .radius(T::Radius::Pill)
                  .hover(ColorRole::Surface)
                  .align(FlexAlign::Center)
                  .visible(false)
                  .onClick([this]() { openOperationsSheet(); })
                  .children(
                      ui::Text()
                          .ref(m_opProgressLbl)
                          .fontSize(T::Type::Caption)
                          .color(ColorRole::Text),
                      ui::ProgressBar()
                          .ref(m_opProgressBar)
                          .barHeight(T::Space::Xs)
                          .width(96.0)
                          .color(ColorRole::Accent),
                      m_opPauseBtn,
                      cancelOpBtn),
              // Free Disk Space Readout + Usage Bar
              ui::HStack()
                  .ref(m_freeSpaceBox)
                  .spacing(T::Space::Sm)
                  .align(FlexAlign::Center)
                  .children(
                      ui::Text()
                          .ref(m_freeSpaceLbl)
                          .fontSize(T::Type::Caption)
                          .color(ColorRole::TextMuted),
                      ui::UsageBar()
                          .ref(m_freeSpaceBar)
                          .barHeight(T::Space::Xs)
                          .fixedWidth(64.0)
                          .track(ColorRole::SurfaceHigh)
                          .color(ColorRole::Accent))),
      0.0);

  FlexItem* rightSheet = ui::HStack()
      .bg(ColorRole::WindowBg, T::Radius::None)
      .children(ui::Child(mainCanvas, 1.0));

  buildSplitPane(rightSheet);
  buildPreviewPane(rightSheet);

  FlexItem* rightPane = ui::VStack()
      .bg(ColorRole::WindowBg, T::Radius::None)
      .children(
          ui::HStack()
              .bg(ColorRole::WindowBg, T::Radius::None)
              .padding(T::Space::None, T::Space::Md)
              .spacing(T::Space::Sm)
              .align(FlexAlign::Center)
              .fixedHeight(T::ControlSize::Header)
              .also([this](FlexItem* f) { m_win->attachDragArea(f); })
              .children(
                  m_sidebarBtn,
                  navArrows,
                  // Unified center bar: [ Breadcrumbs ... ] <-> Inline Search <-> Ctrl+L Path Bar
                  ui::HStack()
                      .ref(m_crumbBar)
                      .bg(ColorRole::Surface, T::Radius::Lg)
                      .padding(T::Space::None, T::Space::Xxs)
                      .spacing(T::Space::Xxs)
                      .align(FlexAlign::Center)
                      .fixedHeight(T::ControlSize::Md)
                      .grow(1.0)
                      .children(
                          ui::BreadcrumbBar()
                              .ref(m_crumbSegs)
                              .onCrumbClicked([this](int, const QString& id) { navigateTo(id, true); })
                              .also([this](BreadcrumbBar* b) {
                                b->setBackground(ColorRole::Transparent, T::Radius::None);
                                b->setPadding(T::Space::None, T::Space::Sm);
                                b->setFixedHeight(T::ControlSize::Md);
                                b->setOnDoubleClick([this]() { openPathBar(); });
                              })
                              .grow(1.0),
                          m_pathMenuBtn),
                  ui::Input(QStringLiteral("Enter path (Tab to complete)..."))
                      .ref(m_pathField)
                      .leadingIcon(IconId::Folder)
                      .controlHeight(T::ControlSize::Md)
                      .visible(false)
                      .onAccepted([this]() { acceptPathBar(); })
                      .onKeyPressed([this](int key, Qt::KeyboardModifiers mods) -> bool {
                        if (key == Qt::Key_Escape) {
                          closePathBar();
                          return true;
                        }
                        if (key == Qt::Key_Tab && mods == Qt::NoModifier) {
                          completePathBar();
                          return true;
                        }
                        return false;
                      })
                      .grow(1.0),
                  ui::Input(QStringLiteral("Search current folder..."))
                      .ref(m_searchBox)
                      .leadingIcon(IconId::Search)
                      .controlHeight(T::ControlSize::Md)
                      .visible(false)
                      .also([](TextField* tf) {
                        tf->setRadius(T::Radius::Pill);
                        tf->setCornerCurve(CornerCurve::Circular);
                      })
                      .onTextChanged([this](const QString& q) {
                        m_filterQuery = q.trimmed();
                        startRecursiveSearchIfNeeded(m_filterQuery);
                        if (!m_filterQuery.isEmpty() && !m_filtered.empty()) {
                          setSingleSelection(0, true);
                        }
                      })
                      .onAccepted([this]() {
                        if (!m_filtered.empty()) {
                          const int target = (m_cursorIdx >= 0 && m_cursorIdx < static_cast<int>(m_filtered.size())) ? m_cursorIdx : 0;
                          m_searchBox->clearFocus();
                          activateRow(target);
                        }
                      })
                      .onKeyPressed([this](int key, Qt::KeyboardModifiers) -> bool {
                        if (key == Qt::Key_Escape) {
                          clearSearchPreservingSelection();
                          return true;
                        }
                        if (key == Qt::Key_Down && !m_filtered.empty()) {
                          m_searchBox->clearFocus();
                          const int next = (m_cursorIdx >= 0 && m_cursorIdx < static_cast<int>(m_filtered.size())) ? m_cursorIdx : 0;
                          setSingleSelection(next, true);
                          return true;
                        }
                        return false;
                      })
                      .grow(1.0),
                  rightActions,
                  m_win->createWindowControls()),
          // Auto-Revealing Unified Capsule Tab Bar (shown only when 2+ tabs)
          ui::TabBar()
              .ref(m_tabBar)
              .autoHide(true)
              .externalModel(true)
              .onTabSelected([this](int idx, const QString&) { switchToTab(idx); })
              .onTabClosed([this](int idx, const QString&) { closeTab(idx); })
              .onAddRequested([this]() {
                const QString base = (m_currentDir.isEmpty() || m_currentDir == recentVirtualPath()) ? QDir::homePath() : m_currentDir;
                openNewTab(base, true);
              }),
          // Right Workspace Canvas
          ui::Child(rightSheet, 1.0));

  // Match HeaderBar active/inactive chrome dimming on the custom Files toolbar
  auto syncNavActive = [this, navArrows, rightActions]() {
    const qreal op = (!m_win || m_win->isActive()) ? 1.0 : 0.58;
    for (QQuickItem* item : std::initializer_list<QQuickItem*>{m_sidebarBtn, navArrows, m_crumbBar, rightActions}) {
      if (!item) continue;
      Motion::toOpacity(item, op, 140, QEasingCurve::OutCubic);
    }
  };
  connect(m_win, &QWindow::activeChanged, this, syncNavActive);

  m_split->setFirstPane(m_sidebar, 224.0, 180.0, 320.0);
  m_split->setSecondPane(rightPane);

  syncViewToggleVisuals();
}

// Multi-Tab Management
void FilesApp::openNewTab(const QString& dir, bool switchTo) {
  TabState t;
  t.dir = dir;
  t.history.push_back(dir);
  t.histIdx = 0;
  m_tabs.push_back(std::move(t));
  if (switchTo || m_activeTab < 0) {
    switchToTab(static_cast<int>(m_tabs.size()) - 1);
  } else {
    rebuildTabs();
  }
}

void FilesApp::switchToTab(int idx) {
  if (idx < 0 || idx >= static_cast<int>(m_tabs.size())) return;
  if (m_activeTab >= 0 && m_activeTab < static_cast<int>(m_tabs.size())) {
    auto& prev = m_tabs[static_cast<std::size_t>(m_activeTab)];
    prev.dir = m_currentDir;
    prev.history = m_history;
    prev.histIdx = m_histIdx;
    prev.selectedPath = m_selectedPath;
  }
  m_activeTab = idx;
  const auto& cur = m_tabs[static_cast<std::size_t>(idx)];
  m_history = cur.history;
  m_histIdx = cur.histIdx;
  m_selectedPath = cur.selectedPath;
  m_multiSelected.clear();
  m_currentDir.clear();
  rebuildTabs();
  navigateTo(cur.dir, false);
}

void FilesApp::closeTab(int idx) {
  if (m_tabs.size() <= 1) {
    m_win->close();
    return;
  }
  if (idx < 0 || idx >= static_cast<int>(m_tabs.size())) return;
  if (m_closedTabs.size() >= 16) m_closedTabs.erase(m_closedTabs.begin());
  m_closedTabs.push_back(m_tabs[static_cast<std::size_t>(idx)]);
  m_tabs.erase(m_tabs.begin() + idx);
  int next = std::min(m_activeTab, static_cast<int>(m_tabs.size()) - 1);
  if (idx < m_activeTab) next = std::max(0, m_activeTab - 1);
  m_activeTab = -1;
  switchToTab(next);
}

void FilesApp::reopenClosedTab() {
  if (m_closedTabs.empty()) return;
  TabState restored = std::move(m_closedTabs.back());
  m_closedTabs.pop_back();
  m_tabs.push_back(std::move(restored));
  switchToTab(static_cast<int>(m_tabs.size()) - 1);
}

void FilesApp::cycleTab(int delta) {
  if (m_tabs.size() <= 1) return;
  const int n = static_cast<int>(m_tabs.size());
  switchToTab((m_activeTab + delta + n) % n);
}

void FilesApp::rebuildTabs() {
  if (!m_tabBar) return;
  std::vector<TabBar::TabSpec> specs;
  specs.reserve(m_tabs.size());
  for (int i = 0; i < static_cast<int>(m_tabs.size()); ++i) {
    const bool active = (i == m_activeTab);
    const QString& dir = active && !m_currentDir.isEmpty() ? m_currentDir : m_tabs[static_cast<std::size_t>(i)].dir;
    const DriveInfo* tabDrive = findEnclosingMount(dir);
    const QString label = (dir == recentVirtualPath())
        ? QStringLiteral("Recent")
        : ((dir == networkVirtualPath())
               ? QStringLiteral("Network")
               : ((dir == trashVirtualPath() || QDir::cleanPath(dir) == QDir::cleanPath(trashFilesDir()))
                      ? QStringLiteral("Trash")
                      : ((tabDrive && QDir::cleanPath(dir) == QDir::cleanPath(QString::fromStdString(tabDrive->mountPath)))
                             ? QString::fromStdString(tabDrive->name)
                             : ((dir == QLatin1String("/")) ? QStringLiteral("File System") : lerp::files::formatFolderTitle(dir)))));

    TabBar::TabSpec spec(QString::number(i), label, IconId::None, true, false);
    spec.onContextMenu = [this, i, dir](QPointF pos) {
      showContextMenu(m_win, pos, {
          {QStringLiteral("Duplicate Tab"), {}, IconId::Plus, false, false, true, false,
           [this, dir]() { openNewTab(dir, true); }},
          {QStringLiteral("Close Other Tabs"), {}, IconId::X, false, false, m_tabs.size() > 1, false,
           [this, i]() {
             if (i < 0 || i >= static_cast<int>(m_tabs.size())) return;
             TabState keep = m_tabs[static_cast<std::size_t>(i)];
             m_tabs.clear();
             m_tabs.push_back(std::move(keep));
             m_activeTab = -1;
             switchToTab(0);
           }},
          MenuItem::makeSeparator(),
          {QStringLiteral("Close Tab"), QStringLiteral("Ctrl+W"), IconId::X, false, true, true, false,
           [this, i]() { closeTab(i); }},
      }, 196.0);
    };
    if (!isVirtualDir(dir)) {
      spec.onDrop = [this, dir](const QList<QUrl>& urls, Qt::DropAction act) { handleDroppedUrls(urls, dir, act); };
      spec.canAcceptDrop = [this, dir](const QList<QUrl>& urls) { return canDropIntoDir(dir, urls); };
    }
    specs.push_back(std::move(spec));
  }
  m_tabBar->setTabs(std::move(specs), m_activeTab, true);
  m_win->relayoutIfDirty(false);
}

// Preferences Persistence (~/.config/lerp/files.json)
QString FilesApp::prefsFilePath() {
  const QString cfgHome = qEnvironmentVariableIsSet("XDG_CONFIG_HOME")
      ? qEnvironmentVariable("XDG_CONFIG_HOME")
      : (QDir::homePath() + QStringLiteral("/.config"));
  return cfgHome + QStringLiteral("/lerp/files.json");
}

void FilesApp::loadPreferences() {
  QFile f(prefsFilePath());
  if (!f.open(QIODevice::ReadOnly)) return;
  const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
  if (!doc.isObject()) return;
  const QJsonObject o = doc.object();
  const QString vm = o.value(QStringLiteral("viewMode")).toString();
  if (vm == QLatin1String("grid")) m_viewMode = ViewMode::Grid;
  else if (vm == QLatin1String("columns")) m_viewMode = ViewMode::Columns;
  else if (vm == QLatin1String("list")) m_viewMode = ViewMode::List;

  const QString sk = o.value(QStringLiteral("sortKey")).toString();
  if (sk == QLatin1String("name")) m_sortKey = SortKey::Name;
  else if (sk == QLatin1String("type")) m_sortKey = SortKey::Type;
  else if (sk == QLatin1String("size")) m_sortKey = SortKey::Size;
  else if (sk == QLatin1String("modified")) m_sortKey = SortKey::Modified;

  if (o.contains(QStringLiteral("sortAsc"))) m_sortAsc = o.value(QStringLiteral("sortAsc")).toBool(false);
  if (o.contains(QStringLiteral("foldersFirst"))) m_foldersFirst = o.value(QStringLiteral("foldersFirst")).toBool(false);
  if (o.contains(QStringLiteral("showHidden"))) m_showHidden = o.value(QStringLiteral("showHidden")).toBool(false);
  if (o.contains(QStringLiteral("previewOpen"))) m_previewOpen = o.value(QStringLiteral("previewOpen")).toBool(false);
  if (o.contains(QStringLiteral("zoom"))) m_zoom = std::clamp(o.value(QStringLiteral("zoom")).toDouble(1.0), 0.65, 1.80);
}

void FilesApp::savePreferences() const {
  QJsonObject o;
  o.insert(QStringLiteral("viewMode"),
           m_viewMode == ViewMode::Grid ? QStringLiteral("grid")
                                        : (m_viewMode == ViewMode::Columns ? QStringLiteral("columns") : QStringLiteral("list")));
  o.insert(QStringLiteral("sortKey"),
           m_sortKey == SortKey::Name ? QStringLiteral("name")
                                      : (m_sortKey == SortKey::Type ? QStringLiteral("type")
                                                                    : (m_sortKey == SortKey::Size ? QStringLiteral("size") : QStringLiteral("modified"))));
  o.insert(QStringLiteral("sortAsc"), m_sortAsc);
  o.insert(QStringLiteral("foldersFirst"), m_foldersFirst);
  o.insert(QStringLiteral("showHidden"), m_showHidden);
  o.insert(QStringLiteral("previewOpen"), m_previewOpen);
  o.insert(QStringLiteral("zoom"), m_zoom);

  const QString path = prefsFilePath();
  QDir().mkpath(QFileInfo(path).absolutePath());
  QSaveFile sf(path);
  if (sf.open(QIODevice::WriteOnly)) {
    sf.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    sf.commit();
  }
}

void FilesApp::applyInitialViewState() {
  const bool isList = (m_viewMode == ViewMode::List);
  const bool isGrid = (m_viewMode == ViewMode::Grid);
  const bool isCols = (m_viewMode == ViewMode::Columns);
  m_listHeaderRow->setVisibleInLayout(isList);
  m_listHeaderSepWrap->setVisibleInLayout(isList);
  m_listView->setVisible(isList);
  m_gridView->setVisible(isGrid);
  m_columnsWrap->setVisibleInLayout(isCols);
  m_previewSep->setVisible(m_previewOpen);
  m_previewPane->setVisibleInLayout(m_previewOpen);
  setZoom(m_zoom);
  syncViewToggleVisuals();
  if (isCols) loadMillerParentAsync();
}

// Live Directory Watching (split pane uses watcher; main pane uses DirectorySession GFileMonitor)
void FilesApp::syncDirectoryWatcher() {
  if (!m_dirWatcher) return;
  const QStringList existing = m_dirWatcher->directories();
  if (!existing.isEmpty()) m_dirWatcher->removePaths(existing);
  if (m_splitPaneOpen && !m_splitDir.isEmpty() && !isVirtualDir(m_splitDir) &&
      !isRemoteLocation(m_splitDir) && QFileInfo(m_splitDir).isDir()) {
    m_dirWatcher->addPath(m_splitDir);
  }
}

bool FilesApp::isVirtualDir(const QString& dir) {
  return dir == recentVirtualPath() || dir == trashVirtualPath() || dir == networkVirtualPath();
}

bool FilesApp::isRemoteLocation(const QString& dir) {
  return FileEngine::isUriLocation(dir) && !isVirtualDir(dir) && !dir.startsWith(QLatin1String("file://"));
}

bool FilesApp::isNetworkDir() const {
  return m_currentDir == networkVirtualPath();
}

bool FilesApp::isRemoteDir() const {
  return isRemoteLocation(m_currentDir);
}

void FilesApp::mountEngineLocationAndOpen(const QString& uri) {
  if (!m_engine || uri.isEmpty()) return;
  m_mountRetryInFlight = true;
  m_win->showToast(QStringLiteral("Connecting to %1…").arg(uri), ToastTone::Neutral, 2200);
  auto disp = m_disp;
  m_engine->mountLocation(uri, [disp, uri](bool ok, QString mountedLoc, QString err) {
    if (!disp->alive.load(std::memory_order_acquire)) return;
    FilesApp* self = disp->owner.data();
    if (!self) return;
    self->m_mountRetryInFlight = false;
    if (ok) {
      self->navigateTo(mountedLoc.isEmpty() ? uri : mountedLoc, false);
    } else if (!err.isEmpty()) {
      self->m_win->showToast(QStringLiteral("Could not connect: %1").arg(err), ToastTone::Danger, 4000);
    }
  });
}

void FilesApp::handleFileManagerDbusRequest(FileManagerDbusRequest req) {
  if (req.urisOrPaths.empty()) return;
  const QString first = req.urisOrPaths.front();
  if (m_win) {
    m_win->show();
    m_win->raise();
    m_win->requestActivate();
  }
  if (req.kind == FileManagerDbusRequest::Kind::Folders) {
    navigateTo(first, true);
  } else if (req.kind == FileManagerDbusRequest::Kind::Items) {
    if (!isRemoteLocation(first) && !isVirtualDir(first)) {
      const QFileInfo fi(first);
      m_pendingSelectPath = fi.absoluteFilePath();
      navigateTo(fi.absolutePath(), true);
    } else {
      const auto loc = FileEngine::locationFromPathOrUri(first);
      if (auto par = loc.parent()) {
        m_pendingSelectPath = first;
        navigateTo(FileEngine::localPathFromLocation(*par), true);
      } else {
        navigateTo(first, true);
      }
    }
  } else if (req.kind == FileManagerDbusRequest::Kind::ItemProperties) {
    const QFileInfo fi(first);
    showPropertiesForPath(first, fi.isDir() ? QStringLiteral("Folder") : QStringLiteral("File"), {}, QStringLiteral("—"));
  }
}

// Navigation & Status Bar
void FilesApp::navigateTo(const QString& dirPath, bool pushHistory) {
  const bool isRecent = (dirPath == recentVirtualPath() || dirPath == QLatin1String("recent:///"));
  const bool isNet = (dirPath == networkVirtualPath() || dirPath == QLatin1String("network:///"));
  const bool isTrash = (dirPath == trashVirtualPath() || dirPath == QLatin1String("trash:///") ||
                        (!FileEngine::isUriLocation(dirPath) &&
                         QDir::cleanPath(dirPath) == QDir::cleanPath(trashFilesDir())));
  const bool isRemote = !isRecent && !isNet && !isTrash && isRemoteLocation(dirPath);
  QString clean = isRecent ? recentVirtualPath()
                           : (isNet ? networkVirtualPath()
                                    : (isTrash ? trashVirtualPath()
                                               : (isRemote ? dirPath : QDir::cleanPath(dirPath))));
  if (clean.isEmpty()) clean = QDir::homePath();
  if (!isRecent && !isNet && !isTrash && !isRemote && !QFileInfo(clean).isDir()) return;

  if (pushHistory && clean != m_currentDir) {
    if (m_histIdx >= 0 && m_histIdx + 1 < static_cast<int>(m_history.size())) {
      m_history.resize(static_cast<std::size_t>(m_histIdx + 1));
    }
    m_history.push_back(clean);
    m_histIdx = static_cast<int>(m_history.size()) - 1;
  }

  m_currentDir = clean;
  m_mountRetryInFlight = false;
  if (m_activeTab >= 0 && m_activeTab < static_cast<int>(m_tabs.size())) {
    m_tabs[static_cast<std::size_t>(m_activeTab)].dir = clean;
    m_tabs[static_cast<std::size_t>(m_activeTab)].history = m_history;
    m_tabs[static_cast<std::size_t>(m_activeTab)].histIdx = m_histIdx;
  }

  if (m_pathBarOpen) closePathBar();
  if (m_searchBarOpen || !m_filterQuery.isEmpty() || !m_searchBox->text().isEmpty()) {
    closeSearchBar();
  }

  m_selectedPath.clear();
  m_multiSelected.clear();
  m_cursorIdx = -1;
  m_anchorIdx = -1;
  m_millerChildEntries.clear();
  m_millerChildSelected.clear();
  if (m_millerCols[2]) m_millerCols[2]->setCount(0);

  const QString title = isRecent ? QStringLiteral("Recent")
                                 : (isNet ? QStringLiteral("Network")
                                          : (isTrash ? QStringLiteral("Trash") : lerp::files::formatFolderTitle(clean)));
  m_win->setTitle(title + QStringLiteral(" — Files"));
  m_backBtn->setEnabled(m_histIdx > 0);
  m_fwdBtn->setEnabled(m_histIdx >= 0 && m_histIdx + 1 < static_cast<int>(m_history.size()));
  m_upBtn->setEnabled(!isRecent && !isNet && !isTrash && clean != QStringLiteral("/"));

  rebuildTabs();
  rebuildBreadcrumbs();
  syncPlaceHighlight();
  if (m_trashBanner) {
    m_trashBanner->setRevealed(isTrash);
  }
  m_deferredDirReload = false;
  syncDirectoryWatcher();
  updatePreviewPane();
  updateStatusLabel();
  updateFreeSpaceBar();
  reloadDir();
}

bool FilesApp::isTrashDir() const {
  return m_currentDir == trashVirtualPath() ||
         (!m_currentDir.isEmpty() && QDir::cleanPath(m_currentDir) == QDir::cleanPath(trashFilesDir()));
}

void FilesApp::updateFreeSpaceBar() {
  if (!m_freeSpaceBox || !m_freeSpaceLbl || !m_freeSpaceBar) return;
  const std::uint64_t fsGen = m_async->freeSpaceGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (m_currentDir.isEmpty() || isVirtualDir(m_currentDir) || isRemoteDir() ||
      m_currentDir.contains(QLatin1String("/gvfs/"))) {
    m_freeSpaceBox->setVisibleInLayout(false);
    return;
  }
  const QByteArray targetPath = QFile::encodeName(m_currentDir);
  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, targetPath, fsGen]() {
    struct statvfs st {};
    const bool ok = (::statvfs(targetPath.constData(), &st) == 0 && st.f_blocks > 0);
    std::int64_t avail = 0;
    double usedRatio = 0.0;
    if (ok) {
      const std::int64_t fr = static_cast<std::int64_t>(st.f_frsize > 0 ? st.f_frsize : st.f_bsize);
      const std::int64_t total = static_cast<std::int64_t>(st.f_blocks) * fr;
      avail = static_cast<std::int64_t>(st.f_bavail) * fr;
      usedRatio = total > 0
          ? std::clamp(static_cast<double>(total - avail) / static_cast<double>(total), 0.0, 1.0)
          : 0.0;
    }
    UiDispatcher<FilesApp>::post(disp, [disp, async, ok, avail, usedRatio, fsGen]() {
      FilesApp* self = disp->owner.data();
      if (!self || async->freeSpaceGen.load(std::memory_order_acquire) != fsGen) return;
      if (!self->m_freeSpaceBox || !self->m_freeSpaceLbl || !self->m_freeSpaceBar) return;
      if (ok) {
        self->m_freeSpaceLbl->setText(QStringLiteral("%1 free").arg(lerp::files::formatBytes(avail)));
        self->m_freeSpaceBar->setValue(usedRatio);
        self->m_freeSpaceBar->setColorRole(usedRatio > 0.88 ? ColorRole::Danger : ColorRole::Accent);
        self->m_freeSpaceBox->setVisibleInLayout(true);
      } else {
        self->m_freeSpaceBox->setVisibleInLayout(false);
      }
    });
  }).detach();
}

void FilesApp::updateStatusLabel() {
  if (!m_statusLbl) return;
  const auto sel = selectedPaths();
  if (!sel.empty()) {
    int folders = 0;
    int files = 0;
    std::int64_t totalBytes = 0;
    QString singleName;
    for (const QString& sp : sel) {
      if (const auto* e = findEntryByPath(sp)) {
        if (sel.size() == 1) singleName = e->name;
        if (e->isDir) ++folders;
        else {
          ++files;
          if (e->sizeBytes > 0) totalBytes += e->sizeBytes;
        }
      }
    }
    QString txt;
    if (sel.size() == 1 && !singleName.isEmpty()) {
      txt = QStringLiteral("“%1” selected").arg(singleName);
    } else if (folders > 0 && files > 0) {
      txt = QStringLiteral("%1 folders, %2 files selected").arg(folders).arg(files);
    } else {
      txt = QStringLiteral("%1 items selected").arg(sel.size());
    }
    if (totalBytes > 0) txt += QStringLiteral(" (%1)").arg(lerp::files::formatBytes(totalBytes));
    m_statusLbl->setText(txt);
  } else {
    int folders = 0;
    int files = 0;
    std::int64_t fileBytes = 0;
    for (int idx : m_filtered) {
      const auto& e = m_entries[static_cast<qsizetype>(idx)];
      if (e.isDir) ++folders;
      else {
        ++files;
        if (e.sizeBytes > 0) fileBytes += e.sizeBytes;
      }
    }
    QString txt;
    if (folders > 0 && files > 0) {
      txt = QStringLiteral("%1 folders, %2 files (%3)").arg(folders).arg(files).arg(lerp::files::formatBytes(fileBytes));
    } else if (folders > 0) {
      txt = folders == 1 ? QStringLiteral("1 folder") : QStringLiteral("%1 folders").arg(folders);
    } else if (files > 0) {
      txt = QStringLiteral("%1 (%2)").arg(files == 1 ? QStringLiteral("1 file") : QStringLiteral("%1 files").arg(files),
                                          lerp::files::formatBytes(fileBytes));
    } else {
      txt = !m_filterQuery.isEmpty() ? QStringLiteral("No matches") : QStringLiteral("Empty folder");
    }
    m_statusLbl->setText(txt);
  }
}

void FilesApp::openNewWindow() {
  const QString bin = QDir::homePath() + QStringLiteral("/.local/bin/lerp-files");
  const QString target = isVirtualDir(m_currentDir) ? QDir::homePath() : m_currentDir;
  QProcess::startDetached(bin, {target});
}

void FilesApp::openContainingFolderForSelected() {
  const auto* e = findSelectedEntry();
  if (!e) return;
  const QString parent = !e->origPath.isEmpty() ? e->origPath : QFileInfo(e->path).absolutePath();
  if (QFileInfo(parent).isDir()) {
    m_pendingSelectPath = e->path;
    navigateTo(parent, true);
  }
}

// Inline Path Bar (Ctrl+L / '/' / '~' + Tab completion)
void FilesApp::openPathBar(const QString& overrideText, bool selectAll) {
  if (m_searchBarOpen) closeSearchBar();
  m_pathBarOpen = true;
  const QString init = !overrideText.isEmpty()
      ? overrideText
      : (m_currentDir == recentVirtualPath() ? QDir::homePath() : m_currentDir);
  m_crumbBar->setVisibleInLayout(false);
  m_pathField->setVisible(true);
  m_pathField->setText(init);
  m_win->relayoutIfDirty(true);
  Motion::fadeIn(m_pathField, 135, 0.985);
  m_pathField->focusInput();
  if (selectAll) m_pathField->selectAll();
  else m_pathField->setCursorPosition(static_cast<int>(init.size()));
}

void FilesApp::closePathBar() {
  if (!m_pathBarOpen) return;
  m_pathBarOpen = false;
  m_pathField->clearFocus();
  m_pathField->setVisible(false);
  m_crumbBar->setVisibleInLayout(true);
  m_win->relayoutIfDirty(true);
  Motion::fadeIn(m_crumbBar, 130, 0.99);
}

void FilesApp::acceptPathBar() {
  QString path = m_pathField->text().trimmed();
  if (path == QLatin1String("trash:") || path == QLatin1String("trash:///")) {
    closePathBar();
    navigateTo(trashVirtualPath(), true);
    return;
  }
  if (path == QLatin1String("network:") || path == QLatin1String("network:///")) {
    closePathBar();
    navigateTo(networkVirtualPath(), true);
    return;
  }
  if (path == QLatin1String("recent:") || path == QLatin1String("recent:///")) {
    closePathBar();
    navigateTo(recentVirtualPath(), true);
    return;
  }
  if (isRemoteLocation(path)) {
    closePathBar();
    navigateTo(path, true);
    return;
  }
  if (path.startsWith(QLatin1Char('~'))) path = QDir::homePath() + path.mid(1);
  else if (!path.startsWith(QLatin1Char('/')) && !isVirtualDir(m_currentDir) && !isRemoteDir()) {
    path = QDir(m_currentDir).filePath(path);
  }
  if (QFileInfo(path).isDir()) {
    closePathBar();
    navigateTo(path, true);
  } else {
    m_win->showToast(QStringLiteral("Folder not found: %1").arg(path), ToastTone::Warning, 2200);
  }
}

void FilesApp::completePathBar() {
  if (const auto completed = completePathText(m_pathField->text())) {
    m_pathField->setText(*completed);
    m_pathField->setCursorPosition(static_cast<int>(completed->size()));
  }
}

void FilesApp::goBack() {
  if (m_histIdx > 0) {
    --m_histIdx;
    navigateTo(m_history[static_cast<std::size_t>(m_histIdx)], false);
  }
}

void FilesApp::goForward() {
  if (m_histIdx >= 0 && m_histIdx + 1 < static_cast<int>(m_history.size())) {
    ++m_histIdx;
    navigateTo(m_history[static_cast<std::size_t>(m_histIdx)], false);
  }
}

void FilesApp::goUp() {
  if (isVirtualDir(m_currentDir) || m_currentDir == QStringLiteral("/")) return;
  if (isRemoteDir()) {
    const auto loc = FileEngine::locationFromPathOrUri(m_currentDir);
    if (auto par = loc.parent()) {
      m_pendingSelectPath = m_currentDir;
      navigateTo(FileEngine::localPathFromLocation(*par), true);
    }
    return;
  }
  const QString exited = m_currentDir;
  QDir d(m_currentDir);
  if (d.cdUp()) {
    m_pendingSelectPath = exited;
    navigateTo(d.absolutePath(), true);
  }
}

} // namespace lerp::files

LERPKIT_APP_ENTRY("files", "org.lerp.Files", "Files", lerp::files::FilesApp)
