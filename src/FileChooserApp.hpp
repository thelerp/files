#pragma once

#include "FileEngine.hpp"
#include "FilesShared.hpp"
#include "FileTypes.h"
#include "GioHelpers.h"
#include "IconThemeCache.hpp"
#include "VolumeHelpers.hpp"
#include "fs/directory_session.h"
#include "lerp/kit/LerpKit.hpp"

#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace lerp::files {

struct FilterRule {
  int type = 0; // 0 = glob, 1 = MIME
  QString pattern;
  QRegularExpression regex;
};

struct FileFilter {
  QString name;
  std::vector<FilterRule> rules;
};

struct ChoiceOption {
  QString id;
  QString label;
};

struct PortalChoice {
  QString id;
  QString label;
  QString value;
  std::vector<ChoiceOption> options; // empty => boolean checkbox ("true"/"false")
};

struct ChooserSpec {
  QString mode = QStringLiteral("open"); // "open", "save", "save-files"
  QString title;
  QString acceptLabel;
  bool multiple = false;
  bool directory = false;
  QString currentFolder;
  QString currentName;
  QStringList saveFiles;
  std::vector<FileFilter> filters;
  int currentFilterIndex = -1;
  std::vector<PortalChoice> choices;
};

class FileChooserApp final : public QObject {
public:
  FileChooserApp(int argc, char* argv[], bool pluginMode);
  ~FileChooserApp() override;

  [[nodiscard]] lerp::kit::Window* window() const noexcept { return m_win; }

protected:
  bool eventFilter(QObject* watched, QEvent* ev) override;

private:
  enum class ViewMode { List, Grid };
  using SortKey = EntrySortKey;

  static constexpr qreal kTypeColW = 96.0;
  static constexpr qreal kSizeColW = 82.0;
  static constexpr qreal kModColW = 118.0;
  static constexpr qreal kPreviewPaneW = 220.0;
  static constexpr qreal kPreviewInnerW = 188.0;

  struct ListRow final : lerp::kit::VirtualRow {
    lerp::kit::FlexItem* root = nullptr;
    lerp::kit::ImageView* iconView = nullptr;
    lerp::kit::Label* nameLbl = nullptr;
    lerp::kit::Label* typeLbl = nullptr;
    lerp::kit::Label* sizeLbl = nullptr;
    lerp::kit::Label* modLbl = nullptr;
    int idx = -1;
    FileChooserApp* app = nullptr;

    QQuickItem* rootItem() const noexcept override { return root; }
    void bind(int index) override {
      boundIndex = index;
      idx = index;
      app->bindListRow(this, index);
    }
  };

  struct GridCell final : lerp::kit::VirtualRow {
    lerp::kit::FlexItem* root = nullptr;
    lerp::kit::ImageView* thumb = nullptr;
    lerp::kit::Label* nameLbl = nullptr;
    int idx = -1;
    FileChooserApp* app = nullptr;

    QQuickItem* rootItem() const noexcept override { return root; }
    void bind(int index) override {
      boundIndex = index;
      idx = index;
      app->bindGridCell(this, index);
    }
  };

  VolumeOpCallbacks makeVolumeCallbacks();

  // Views, sidebar, breadcrumbs, preview (FileChooserViews.cpp)
  void buildHeaderInto(lerp::kit::HeaderBar* hdr);
  void buildBody();
  void buildFooterInto(lerp::kit::FlexItem* parentPane);
  void setZoom(double z);
  void scrollCursorIntoView(int idx);
  void rebuildSidebar();
  void refreshDrivesAsync();
  void mountAndOpenDrive(const std::string& volId, const QString& name);
  void unmountDrive(const std::string& volId, const QString& name, const QString& mountPath);
  void ejectDrive(const std::string& volId, const QString& name, const QString& mountPath);
  void rebuildBreadcrumbs();
  void togglePathEdit(bool edit, const QString& overrideText = {}, bool selectAll = true);
  void commitPathInput();
  void completePathInput();
  void toggleSearch(bool forceOpen = false);
  void setViewMode(ViewMode mode);
  void togglePreviewPane();
  void openSortMenu();
  void updateViewportVisibility();
  void refreshViews();
  void requestThumbAsync(const QString& path, int dim, bool priority = false, qint64 modifiedMs = 0);
  void bindListRow(ListRow* row, int index);
  void bindGridCell(GridCell* cell, int index);
  void updatePreview();
  void scheduleDirectoryProjection(const luciole::DirectorySnapshot& snap);
  void applyFilteredEntries(std::vector<lerp::files::FileEntry> filtered);

  // Shortcuts, selection, navigation, portal filters/choices/accept (FileChooserApp.cpp)
  void installShortcuts();
  void focusSaveFilenameStem();
  void setSingleSelection(int idx, bool scroll, bool manual);
  void selectRangeTo(int idx, bool scroll);
  void selectByPath(const QString& path, bool scroll, bool manual);
  void closeSearchPreservingSelection();
  bool handleViewKeyPress(int key, Qt::KeyboardModifiers mods, const QString& text);
  void openChoicesPopover(lerp::kit::Button* anchorBtn);
  void showNewFolderDialog();
  void showOverwriteConfirm(const QString& targetPath);
  void navigateTo(const QString& dirPath, bool pushHistory);
  void goBack();
  void goForward();
  void goUp();
  void reloadCurrentDir();
  bool matchesActiveFilter(const lerp::files::FileEntry& e) const;
  void applyFilterAndSort();
  void onItemClicked(int index, Qt::KeyboardModifiers mods = Qt::NoModifier);
  void onItemDoubleClicked(int index);
  void syncAcceptState();
  void acceptSelection();
  void finishWithPaths(const QStringList& paths);

  bool m_pluginMode = false;
  ChooserSpec m_spec;
  std::shared_ptr<lerp::kit::UiDispatcher<FileChooserApp>> m_disp;
  lerp::kit::Window* m_win = nullptr;

  // Navigation & state
  QString m_currentDir;
  QString m_pendingSelectPath;
  std::vector<QString> m_history;
  int m_histPos = -1;
  int m_cursorIdx = -1;
  int m_anchorIdx = -1;
  bool m_showHidden = false;
  bool m_foldersFirst = false;
  bool m_pathEditMode = false;
  bool m_searchOpen = false;
  bool m_previewOpen = false;
  bool m_showAllOverride = false;
  int m_activeFilterIdx = -1;
  QString m_searchQuery;
  ViewMode m_viewMode = ViewMode::List;
  SortKey m_sortKey = SortKey::Name;
  bool m_sortAsc = true;
  double m_zoom = 1.0;
  int m_wheelZoomAccum = 0;

  std::atomic<std::uint64_t> m_scanGen{0};
  std::atomic<std::uint64_t> m_projectionGen{0};
  std::atomic<std::uint64_t> m_previewGen{0};
  std::unique_ptr<luciole::DirectorySession> m_dirSession;
  ThumbnailScheduler m_thumbScheduler;
  SnapshotTracker m_snapTracker;
  QVector<lerp::files::FileEntry> m_allEntries;
  std::vector<lerp::files::FileEntry> m_filtered;
  std::unordered_set<std::string> m_selected;
  std::vector<DriveInfo> m_drives;
  QTimer* m_volTimer = nullptr;
  std::unique_ptr<VolumeWatcher> m_volWatcher;

  // Widgets
  lerp::kit::Button* m_backBtn = nullptr;
  lerp::kit::Button* m_fwdBtn = nullptr;
  lerp::kit::Button* m_upBtn = nullptr;
  lerp::kit::Segmented* m_viewSeg = nullptr;
  lerp::kit::Button* m_sortBtn = nullptr;

  lerp::kit::BreadcrumbBar* m_crumbBar = nullptr;
  lerp::kit::TextField* m_pathInput = nullptr;
  lerp::kit::SearchField* m_searchField = nullptr;
  lerp::kit::Sidebar* m_sidebar = nullptr;

  lerp::kit::FlexItem* m_listHeader = nullptr;
  lerp::kit::Label* m_hdrNameLbl = nullptr;
  lerp::kit::Label* m_hdrTypeLbl = nullptr;
  lerp::kit::Label* m_hdrSizeLbl = nullptr;
  lerp::kit::Label* m_hdrModLbl = nullptr;
  lerp::kit::Divider* m_listHdrSep = nullptr;
  lerp::kit::StatusPage* m_emptyState = nullptr;
  lerp::kit::VirtualList* m_listView = nullptr;
  lerp::kit::VirtualGrid* m_gridView = nullptr;

  lerp::kit::Divider* m_previewSep = nullptr;
  lerp::kit::FlexItem* m_previewPane = nullptr;
  lerp::kit::ImageView* m_previewImg = nullptr;
  lerp::kit::Label* m_previewName = nullptr;
  lerp::kit::Label* m_previewMeta = nullptr;
  lerp::kit::Label* m_previewText = nullptr;

  lerp::kit::TextField* m_saveNameField = nullptr;
  lerp::kit::Button* m_restoreNameBtn = nullptr;
  lerp::kit::ComboBox* m_filterCombo = nullptr;
  lerp::kit::Label* m_statusLbl = nullptr;
  lerp::kit::Button* m_acceptBtn = nullptr;
};

} // namespace lerp::files
