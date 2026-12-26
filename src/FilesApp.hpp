#pragma once

#include "FileEngine.hpp"
#include "FileManagerDbus.hpp"
#include "FilesShared.hpp"
#include "FileTypes.h"
#include "GioHelpers.h"
#include "IconThemeCache.hpp"
#include "VolumeHelpers.hpp"
#include "fs/directory_session.h"
#include "fs/network_listing.h"
#include "fs/recursive_search.h"
#include "lerp/kit/LerpKit.hpp"

#include <QDateTime>
#include <QDir>
#include <QFileDevice>
#include <QFileSystemWatcher>
#include <QMimeDatabase>
#include <QPair>
#include <QPointF>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lerp::files {

struct BookmarkEntry {
  QString path;
  QString label;
};

struct TabState {
  QString dir;
  std::vector<QString> history;
  int histIdx = -1;
  QString selectedPath;
};

inline QString recentVirtualPath() { return QStringLiteral("recent://"); }
inline QString trashVirtualPath() { return QStringLiteral("trash://"); }
inline QString networkVirtualPath() { return QStringLiteral("network://"); }
inline QString trashFilesDir() { return QDir::homePath() + QStringLiteral("/.local/share/Trash/files"); }

inline bool isPathOrAncestor(const QString& ancestor, const QString& candidate) {
  const QString a = QDir::cleanPath(ancestor);
  const QString c = QDir::cleanPath(candidate);
  if (a.isEmpty() || c.isEmpty()) return false;
  if (a == c) return true;
  if (a == QLatin1String("/")) return c.startsWith(QLatin1Char('/'));
  return c.startsWith(a + QLatin1Char('/'));
}

inline bool isValidSingleName(const QString& name) {
  if (name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..")) return false;
  return !name.contains(QLatin1Char('/')) && !name.contains(QLatin1Char('\\')) && !name.contains(QChar(0));
}

inline bool isExtractableArchiveName(const QString& name) {
  const QString low = name.toLower();
  static const char* kExts[] = {
      ".zip", ".tar", ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2",
      ".tar.zst", ".tzst", ".7z", ".rar", ".cbz",
  };
  for (const char* ext : kExts) {
    if (low.endsWith(QLatin1String(ext))) return true;
  }
  return false;
}

QVector<lerp::files::FileEntry> scanTrashEntriesSync();
QVector<lerp::files::FileEntry> scanRecentFilesSync();
bool isVirtualOrPseudoRoot(const std::string& p);
std::int64_t computeFolderSizeCapped(const std::filesystem::path& root, std::atomic<std::uint64_t>& genFlag,
                                     std::uint64_t expectedGen, int maxEntries = 25000,
                                     int* remainingBudget = nullptr);
std::vector<QString> listTemplatesSync();
QString userBookmarksFile();
std::vector<BookmarkEntry> loadUserBookmarks();
void saveUserBookmarks(const std::vector<BookmarkEntry>& items);

class FilesApp final : public QObject {
public:
  struct AsyncState {
    std::atomic<std::uint64_t> scanGen{0};
    std::atomic<std::uint64_t> folderSizeGen{0};
    std::atomic<std::uint64_t> projectionGen{0};
    std::atomic<std::uint64_t> splitScanGen{0};
    std::atomic<std::uint64_t> previewGen{0};
    std::atomic<std::uint64_t> drivesGen{0};
    std::atomic<std::uint64_t> searchGen{0};
    std::atomic<std::uint64_t> freeSpaceGen{0};

    std::mutex sizeCacheMu;
    std::unordered_map<std::string, std::int64_t> folderSizeCache;
  };

  FilesApp(int argc, char* argv[], bool pluginMode);
  ~FilesApp() override;

  [[nodiscard]] lerp::kit::Window* window() const noexcept { return m_win; }

protected:
  bool eventFilter(QObject* watched, QEvent* ev) override;

private:
  enum class ViewMode { Grid, List, Columns };
  using SortKey = EntrySortKey;

  static constexpr qreal kTypeColW = 112.0;
  static constexpr qreal kSizeColW = 104.0;
  static constexpr qreal kModColW = 142.0;
  static constexpr qreal kPreviewPaneW = 274.0;

  struct FileListRow final : lerp::kit::VirtualRow {
    FilesApp* app = nullptr;
    lerp::kit::FlexItem* root = nullptr;
    lerp::kit::Icon* checkIc = nullptr;
    lerp::kit::ImageView* iconImg = nullptr;
    lerp::kit::Label* nameLbl = nullptr;
    lerp::kit::Label* typeLbl = nullptr;
    lerp::kit::Label* sizeLbl = nullptr;
    lerp::kit::Label* modLbl = nullptr;

    QQuickItem* rootItem() const noexcept override { return root; }
    static std::unique_ptr<lerp::kit::VirtualRow> create(FilesApp* app, QQuickItem* parent);
    void bind(int index) override;
  };

  struct FileGridTile final : lerp::kit::VirtualRow {
    FilesApp* app = nullptr;
    lerp::kit::FlexItem* root = nullptr;
    lerp::kit::ImageView* iconImg = nullptr;
    lerp::kit::Label* nameLbl = nullptr;

    QQuickItem* rootItem() const noexcept override { return root; }
    static std::unique_ptr<lerp::kit::VirtualRow> create(FilesApp* app, QQuickItem* parent);
    void bind(int index) override;
  };

  struct CompactDirRow final : lerp::kit::VirtualRow {
    FilesApp* app = nullptr;
    int colSlot = 0; // 0 = parent, 1 = current, 2 = child, 3 = split pane
    lerp::kit::FlexItem* root = nullptr;
    lerp::kit::ImageView* iconImg = nullptr;
    lerp::kit::Label* nameLbl = nullptr;
    lerp::kit::Icon* chevIc = nullptr;

    QQuickItem* rootItem() const noexcept override { return root; }
    static std::unique_ptr<lerp::kit::VirtualRow> create(FilesApp* app, int slot, QQuickItem* parent);
    void bind(int index) override;
  };

  // Window bootstrap, tabs, preferences, navigation & path bar (FilesApp.cpp)
  void installShortcuts();
  void buildUi();
  void openNewTab(const QString& dir, bool switchTo);
  void switchToTab(int idx);
  void closeTab(int idx);
  void reopenClosedTab();
  void cycleTab(int delta);
  void rebuildTabs();
  static QString prefsFilePath();
  void loadPreferences();
  void savePreferences() const;
  void applyInitialViewState();
  void syncDirectoryWatcher();
  static bool isVirtualDir(const QString& dir);
  static bool isRemoteLocation(const QString& dir);
  void navigateTo(const QString& dirPath, bool pushHistory);
  bool isTrashDir() const;
  bool isNetworkDir() const;
  bool isRemoteDir() const;
  void handleFileManagerDbusRequest(FileManagerDbusRequest req);
  void syncEngineDrivesToUi();
  void mountEngineLocationAndOpen(const QString& uri);
  void updateFreeSpaceBar();
  void updateStatusLabel();
  void openNewWindow();
  void openContainingFolderForSelected();
  void openPathBar(const QString& overrideText = {}, bool selectAll = true);
  void closePathBar();
  void acceptPathBar();
  void completePathBar();
  void goBack();
  void goForward();
  void goUp();

  // Sidebar, bookmarks, GIO drives & breadcrumbs (FilesSidebar.cpp)
  bool isBookmarked(const QString& dirPath) const;
  bool isFixedPlacePath(const QString& dirPath) const;
  void rebuildSidebar();
  void rebuildBookmarks();
  void toggleBookmarkForPath(const QString& dirPath);
  void populateDrivesAsync();
  static bool isPathUnderMount(const QString& path, const QString& mountPath);
  void evictTabsForMount(const QString& mountPath);
  void applyDrives(const std::vector<DriveInfo>& drives);
  void openDriveMenu(const DriveInfo& d, QPointF pos);
  VolumeOpCallbacks makeVolumeCallbacks();
  void mountAndOpenDrive(const std::string& volId, const QString& name = {});
  void unmountDrive(const std::string& volId, const QString& name, const QString& mountPath);
  void ejectDrive(const std::string& volId, const QString& name, const QString& mountPath);
  const DriveInfo* findEnclosingMount(const QString& dir) const;
  void rebuildBreadcrumbs();
  void toggleSidebar();
  void syncPlaceHighlight();

  // Views, virtual rows, icons/thumbs, sorting, Miller columns & view toggles (FilesViews.cpp)
  void buildMainViews(lerp::kit::FlexItem* mainCanvas);
  QImage resolveEntryIcon(const lerp::files::FileEntry& e, int dim);
  void requestThumbForView(const QString& path, int dim, bool priority = false);
  void requestThumbForEntry(const lerp::files::FileEntry& e, int dim, bool priority = false);
  void requestCatalogueMetadataForEntry(const lerp::files::FileEntry& e);
  void patchCatalogueFacts(const luciole::DirectorySnapshot& snap);
  void updateCataloguePolicy();
  void rebuildPathIndex();
  [[nodiscard]] const lerp::files::FileEntry* findEntryByPath(const QString& path) const;
  [[nodiscard]] lerp::files::FileEntry* findEntryByPath(const QString& path);
  void scheduleDirectoryProjection(const luciole::DirectorySnapshot& snap);
  void applyProjectedDirectory(
      QVector<lerp::files::FileEntry> entries,
      std::vector<int> filtered,
      bool isReady,
      bool isIncremental,
      std::uint64_t snapGen,
      std::size_t snapCount,
      bool isCatalogue,
      std::unordered_map<QString, std::pair<std::size_t, std::uint64_t>> catalogueLookup);
  void commitFilteredIndices(std::vector<int> filtered);
  void loadMillerParentAsync();
  void updateViewportVisibility();
  void applyFilterAndSort();
  void refreshAllViews();
  const lerp::files::FileEntry* entryForCompactSlot(int slot, int idx) const;
  void onCompactRowClicked(int slot, int idx);
  void onCompactRowActivated(int slot, int idx);
  void loadMillerChild(const QString& dirPath);
  void setViewMode(ViewMode m);
  void syncViewToggleVisuals();
  void stepZoom(double delta) { setZoom(m_zoom + delta); }
  void setZoom(double z);
  void toggleHidden();
  void toggleSelectMode();
  void toggleSort(SortKey k);

  // Directory scanning, folder-size worker, selection, search & keyboard (FilesBrowse.cpp)
  void invalidateFolderSizeCacheFor(const QString& dirPath);
  void reloadDir();
  void startFolderSizeWorker(std::uint64_t gen);
  void clearSelection();
  bool isSelectedPath(const QString& p) const;
  bool isCutPath(const QString& p) const;
  std::vector<QString> selectedPaths() const;
  void scrollCursorIntoView(int idx);
  void setSingleSelection(int idx, bool scroll);
  void selectRangeTo(int idx, bool scroll);
  void selectByPath(const QString& path, bool scroll);
  void selectAllFiltered();
  void selectForContextMenu(int filteredIdx);
  void onRowClicked(int filteredIdx, Qt::KeyboardModifiers mods = Qt::NoModifier, Qt::MouseButton btn = Qt::LeftButton);
  void selectRow(int filteredIdx) { setSingleSelection(filteredIdx, false); }
  void invertSelection();
  void openSearchBar(const QString& initialText = {}, bool selectAll = false);
  void startRecursiveSearchIfNeeded(const QString& query);
  void closeSearchBar();
  void clearSearchPreservingSelection();
  bool handleViewKeyPress(int key, Qt::KeyboardModifiers mods, const QString& text);
  const lerp::files::FileEntry* findSelectedEntry() const;
  void launchFileOrNotify(const lerp::files::FileEntry& e);
  void runExecutableFile(const QString& path, bool inTerminal);
  void activateRow(int filteredIdx);
  void activateSelected();

  // File operations: DnD, Trash, Delete, Clipboard, Transfer, Archive, Undo/Redo (FilesOperations.cpp)
  lerp::kit::DragPayload makeDragPayloadForEntry(const lerp::files::FileEntry* e);
  lerp::kit::DragPayload makeDragPayloadForRow(int idx);
  bool canDropIntoDir(const QString& destDir, const QList<QUrl>& urls) const;
  bool canDropOnRow(int idx, const QList<QUrl>& urls) const;
  void handleDropOnRow(int idx, const QList<QUrl>& urls, Qt::DropAction act);
  void handleDroppedUrls(const QList<QUrl>& urls, const QString& destDir, Qt::DropAction action);
  void handleDropToTrash(const QList<QUrl>& urls);
  void trashSelected();
  void trashPaths(const std::vector<QString>& sel);
  void restoreSelectedFromTrash();
  void restoreTrashUris(const std::vector<QString>& trashUris);
  void confirmEmptyTrash();
  void executePermanentDelete(const std::vector<QString>& targets, bool areTrashUris);
  void permanentDeleteSelected();
  void copySelectedToClipboard(bool cut);
  void copySelectedPathsToClipboard();
  bool hasClipboardFiles() const;
  static bool pathExistsOrSymlink(const QString& p);
  static QString uniqueDestPath(const QString& dir, const QString& baseName, bool isCopy);
  void updateEngineProgress(bool active, bool pausable, bool paused, const QString& label, double fraction, int activeCount);
  void openOperationsSheet();
  void cancelActiveTransfer();
  void togglePauseActiveTransfer();
  void pasteFromClipboard();
  void pasteIntoDir(const QString& destDir);
  void transferPathsToDir(std::vector<QString> sources, const QString& destDir, bool cut);
  void transferSelectedToSplitPane(bool move);
  void duplicateSelected();
  void createLinkForSelected();
  void extractArchiveHere(const QString& archivePath);
  void undoLastAction();
  void redoLastAction();

  // Dialogs: Properties, Disk Properties, Conflict, Compress, Batch Rename, All Apps, Shortcuts (FilesDialogs.cpp)
  static QString formatFileSystemLabel(const QString& rawFs);
  static QString formatPermsRwx(QFileDevice::Permissions p);
  static QString formatAccessSummary(QFileDevice::Permissions p, bool readOnly = false);
  static QString formatFriendlyDateTime(const QDateTime& dt);
  static lerp::kit::FlexItem* makePropsHero(const QImage& heroImg, lerp::kit::IconId fallbackIcon,
                                            const QString& title, const QString& subtitle);
  static lerp::kit::ActionRow* addPropsRow(lerp::kit::PreferencesGroup* group, const QString& title, const QString& value,
                                           QQuickItem* suffix = nullptr);
  lerp::kit::FlexItem* buildStorageUsageCard(std::int64_t bytesTotal, std::int64_t bytesUsed, std::int64_t bytesFree,
                                             const QString& cleanBlockDev);
  void showDriveProperties(const DriveInfo& d);
  void showMultiProperties(int totalCount, const QString& summary, const QString& location, const QString& sizeDisplay);
  void showPropertiesSelected();
  void showPropertiesForPath(const QString& path, const QString& typeText, const QString& mimeType,
                             const QString& sizeDisplay);
  void showEngineConflictDialog(const luciole::TransferConflict& conflict, bool allowReplace,
                                std::function<void(luciole::TransferConflictChoice, bool applyAll)> onResolved);
  void showArchivePasswordDialog(const luciole::ArchivePasswordRequest& req,
                                 std::function<void(std::optional<QString>)> onResolved);
  void showArchiveLinkReviewDialog(const std::shared_ptr<const luciole::ArchiveLinkRequest>& req,
                                   std::function<void(std::optional<luciole::ArchiveLinkChoice>)> onResolved);
  void showMountPromptDialog(const MountPromptView& prompt,
                             std::function<void(std::optional<MountAnswerInput>)> onResolved);
  void promptConnectToServer();
  void openArchiveBrowser(const QString& archivePath);
  void openPermissionsSheetForSelected();
  void openDiskUsageForDir(const QString& dirPath);
  void promptCompressSelected();
  void showAllAppsChooser(const std::vector<std::string>& stdPaths, const std::string& mime);
  void promptNewDocument();
  void promptNewFolder();
  void promptBatchRename(const std::vector<QString>& paths);
  void promptRenameSelected();
  void showShortcuts();

  // Context menus, Open With menu, View popover, Overflow menu, Templates & Terminal (FilesMenus.cpp)
  static QPair<QString, QString> detectTerminal();
  void openTerminalInDir(const QString& targetDir);
  void openTerminalHere();
  void createDocumentFromTemplate(const QString& templatePath);
  void openNewDocumentMenu(QPointF pos);
  void openCurrentFolderMenu();
  void openCurrentFolderMenuAt(QPointF pos, bool highlightPathBtn);
  void openCompactItemMenu(int slot, int idx, QPointF pos);
  void openWithAppsMenu(const std::vector<QString>& paths, const QString& mimeType, QPointF pos);
  void openItemMenu(int rowIdx, QPointF pos);
  void openWithMenu();
  void openViewOptionsPopover();
  void openOverflowMenu();

  // Preview pane & Split secondary pane (FilesPreview.cpp)
  void buildSplitPane(lerp::kit::FlexItem* rightSheet);
  void buildPreviewPane(lerp::kit::FlexItem* rightSheet);
  void updatePreviewPane();
  void updatePreviewPaneForEntry(const lerp::files::FileEntry& e);
  void togglePreview();
  void toggleSplitPane();
  void splitPaneGoUp();
  void loadSplitDir(const QString& dir);
  void openDirInSplitPane(const QString& dir);

  // State
  bool m_pluginMode = false;
  bool m_showHidden = false;
  bool m_foldersFirst = false;
  bool m_selectMode = false;
  bool m_previewOpen = false;
  bool m_splitPaneOpen = false;
  bool m_deferredDirReload = false;
  ViewMode m_viewMode = ViewMode::Grid;
  SortKey m_sortKey = SortKey::Modified;
  bool m_sortAsc = false;
  double m_zoom = 1.0;
  int m_wheelZoomAccum = 0;

  std::shared_ptr<lerp::kit::UiDispatcher<FilesApp>> m_disp;
  std::shared_ptr<AsyncState> m_async;
  std::unique_ptr<FileEngine> m_engine;
  std::unique_ptr<luciole::DirectorySession> m_dirSession;
  std::unique_ptr<luciole::NetworkListing> m_networkListing;
  std::unique_ptr<luciole::RecursiveSearch> m_recursiveSearch;
  std::unique_ptr<FileManagerDbus> m_dbusService;
  std::function<void()> m_refreshOpsSheet;
  bool m_mountRetryInFlight = false;
  QFileSystemWatcher* m_dirWatcher = nullptr;
  QTimer* m_dirReloadTimer = nullptr;
  ThumbnailScheduler m_thumbScheduler;
  SnapshotTracker m_snapTracker;
  std::unordered_map<QString, int> m_pathToEntryIdx;
  std::unordered_map<QString, std::pair<std::size_t, std::uint64_t>> m_catalogueLookup;
  std::vector<BookmarkEntry> m_bookmarks;
  std::vector<DriveInfo> m_drives;
  std::unordered_map<std::string, std::pair<QString, QString>> m_extIconCache;
  QString m_millerParentForDir;

  lerp::kit::Window* m_win = nullptr;
  QMimeDatabase m_mimeDb;

  std::vector<TabState> m_tabs;
  std::vector<TabState> m_closedTabs;
  int m_activeTab = -1;
  QString m_currentDir;
  QString m_selectedPath;
  QString m_pendingSelectPath;
  std::unordered_set<QString> m_multiSelected;
  int m_cursorIdx = -1;
  int m_anchorIdx = -1;
  bool m_pathBarOpen = false;
  bool m_searchBarOpen = false;
  std::set<QString> m_clipPaths;
  bool m_clipCut = false;
  QString m_filterQuery;
  std::vector<QString> m_history;
  int m_histIdx = -1;

  QVector<lerp::files::FileEntry> m_baseEntries;
  QVector<lerp::files::FileEntry> m_entries;
  std::vector<int> m_filtered;
  QVector<lerp::files::FileEntry> m_millerParentEntries;
  QVector<lerp::files::FileEntry> m_millerChildEntries;
  QString m_millerChildSelected;

  QString m_splitDir;
  QString m_splitSelectedPath;
  QVector<lerp::files::FileEntry> m_splitEntries;

  // Widgets
  lerp::kit::TabBar* m_tabBar = nullptr;
  lerp::kit::Button* m_sidebarBtn = nullptr;
  lerp::kit::Button* m_backBtn = nullptr;
  lerp::kit::Button* m_fwdBtn = nullptr;
  lerp::kit::Button* m_upBtn = nullptr;
  lerp::kit::FlexItem* m_crumbBar = nullptr;
  lerp::kit::BreadcrumbBar* m_crumbSegs = nullptr;
  lerp::kit::Button* m_pathMenuBtn = nullptr;
  lerp::kit::TextField* m_pathField = nullptr;
  lerp::kit::TextField* m_searchBox = nullptr;
  lerp::kit::Button* m_searchToggleBtn = nullptr;
  lerp::kit::FlexItem* m_viewSplitPill = nullptr;
  lerp::kit::Button* m_viewToggleBtn = nullptr;
  lerp::kit::Button* m_viewMenuBtn = nullptr;
  lerp::kit::Button* m_menuBtn = nullptr;

  lerp::kit::SplitView* m_split = nullptr;
  lerp::kit::Sidebar* m_sidebar = nullptr;
  std::vector<QString> m_fixedPlacePaths;
  lerp::kit::InlineMessage* m_trashBanner = nullptr;
  lerp::kit::Label* m_statusLbl = nullptr;
  lerp::kit::FlexItem* m_opProgressBox = nullptr;
  lerp::kit::Label* m_opProgressLbl = nullptr;
  lerp::kit::ProgressBar* m_opProgressBar = nullptr;
  lerp::kit::Button* m_opPauseBtn = nullptr;
  lerp::kit::FlexItem* m_freeSpaceBox = nullptr;
  lerp::kit::Label* m_freeSpaceLbl = nullptr;
  lerp::kit::UsageBar* m_freeSpaceBar = nullptr;

  lerp::kit::FlexItem* m_listHeaderRow = nullptr;
  lerp::kit::FlexItem* m_listHeaderSepWrap = nullptr;
  lerp::kit::Label* m_hdrNameLbl = nullptr;
  lerp::kit::Label* m_hdrTypeLbl = nullptr;
  lerp::kit::Label* m_hdrSizeLbl = nullptr;
  lerp::kit::Label* m_hdrModLbl = nullptr;
  lerp::kit::StatusPage* m_emptyState = nullptr;
  lerp::kit::VirtualList* m_listView = nullptr;
  lerp::kit::VirtualGrid* m_gridView = nullptr;
  lerp::kit::FlexItem* m_columnsWrap = nullptr;
  lerp::kit::VirtualList* m_millerCols[3] = {nullptr, nullptr, nullptr};

  lerp::kit::Divider* m_splitPaneSep = nullptr;
  lerp::kit::FlexItem* m_splitPaneWrap = nullptr;
  lerp::kit::Label* m_splitPathLbl = nullptr;
  lerp::kit::VirtualList* m_splitListView = nullptr;

  lerp::kit::Divider* m_previewSep = nullptr;
  lerp::kit::FlexItem* m_previewPane = nullptr;
  lerp::kit::Label* m_prevEmptyLbl = nullptr;
  lerp::kit::FlexItem* m_prevDetailsBox = nullptr;
  lerp::kit::ImageView* m_prevImg = nullptr;
  lerp::kit::Label* m_prevNameLbl = nullptr;
  lerp::kit::Label* m_prevTypeLbl = nullptr;
  lerp::kit::Label* m_prevSizeLbl = nullptr;
  lerp::kit::Label* m_prevModLbl = nullptr;
  lerp::kit::Label* m_prevLocLbl = nullptr;
  lerp::kit::FlexItem* m_prevTextWrap = nullptr;
  lerp::kit::Label* m_prevTextLbl = nullptr;
  lerp::kit::Button* m_prevOpenBtn = nullptr;
  lerp::kit::Button* m_prevOpenWithBtn = nullptr;
};

} // namespace lerp::files
