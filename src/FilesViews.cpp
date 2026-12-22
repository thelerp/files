// Recycled List/Grid/Miller Column virtual rows, view builders, icon/thumbnail
// resolution, filtering/sorting, Miller column navigation, and view/zoom toggles.
#include "FilesApp.hpp"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <thread>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

// Recycled List View Row (52px spacious row, 36px icon, left-aligned columns)
std::unique_ptr<VirtualRow> FilesApp::FileListRow::create(FilesApp* app, QQuickItem* parent) {
  auto r = std::make_unique<FileListRow>();
  r->app = app;
  r->root = new FlexItem(FlexDirection::Row, parent);
  r->root->setPadding(Tokens::Space::None, Tokens::Space::Md + Tokens::Space::Xxs);
  r->root->setSpacing(Tokens::Space::None);
  r->root->setAlign(FlexAlign::Center);
  r->root->setRadius(Tokens::Radius::Md);
  r->root->setOnClickEx([row = r.get()](Qt::KeyboardModifiers mods, Qt::MouseButton btn) {
    if (row->boundIndex >= 0) row->app->onRowClicked(row->boundIndex, mods, btn);
  });
  r->root->setOnDoubleClick([row = r.get()]() {
    if (row->boundIndex >= 0) row->app->activateRow(row->boundIndex);
  });
  r->root->setOnContextMenu([row = r.get()](QPointF pos) {
    if (row->boundIndex >= 0) {
      row->app->selectForContextMenu(row->boundIndex);
      row->app->openItemMenu(row->boundIndex, pos);
    }
  });
  r->root->setOnDragStart([row = r.get()]() {
    return row->boundIndex >= 0 ? row->app->makeDragPayloadForRow(row->boundIndex) : DragPayload{};
  });
  r->root->setOnDragFinished([row = r.get()](Qt::DropAction act) {
    if (act == Qt::MoveAction) row->app->reloadDir();
  });
  r->root->setOnDrop(
      [row = r.get()](const QList<QUrl>& urls, Qt::DropAction act) {
        if (row->boundIndex >= 0) row->app->handleDropOnRow(row->boundIndex, urls, act);
      },
      [row = r.get()](const QList<QUrl>& urls) {
        return row->boundIndex >= 0 && row->app->canDropOnRow(row->boundIndex, urls);
      });

  // Column 1: Name (icon + filename)
  auto* nameCell = new FlexItem(FlexDirection::Row);
  nameCell->setPadding(Tokens::Space::None, Tokens::Space::Sm);
  nameCell->setSpacing(Tokens::Space::Md);
  nameCell->setAlign(FlexAlign::Center);

  r->checkIc = new Icon();
  r->checkIc->setIcon(IconId::CircleCheck);
  r->checkIc->setSize(15.0);
  r->checkIc->setVisibleInLayout(false);
  nameCell->addChild(r->checkIc, 0.0);

  r->iconImg = new ImageView();
  r->iconImg->setFit(ImageFit::Contain);
  r->iconImg->setFixedSize(Tokens::ControlSize::Lg, Tokens::ControlSize::Lg);
  nameCell->addChild(r->iconImg, 0.0);

  r->nameLbl = new Label();
  r->nameLbl->setFontSize(Tokens::Type::BodySm);
  r->nameLbl->setColorRole(ColorRole::Text);
  r->nameLbl->setElide(TextElide::Right);
  nameCell->addChild(r->nameLbl, 1.0);
  r->root->addChild(nameCell, 1.0);

  auto addMetaCell = [&r](qreal width, Label*& outLbl) {
    auto* sp = new Spacer();
    sp->setImplicitWidth(Tokens::Border::Hairline);
    r->root->addChild(sp, 0.0);

    auto* cell = new FlexItem(FlexDirection::Row);
    cell->setFixedWidth(width);
    cell->setPadding(Tokens::Space::None, Tokens::Space::Sm + Tokens::Space::Xxs);
    cell->setAlign(FlexAlign::Center);
    outLbl = new Label();
    outLbl->setFontSize(Tokens::Type::BodySm);
    outLbl->setColorRole(ColorRole::TextMuted);
    outLbl->setTextAlign(TextAlign::Start);
    outLbl->setElide(TextElide::Right);
    cell->addChild(outLbl, 1.0);
    r->root->addChild(cell, 0.0);
  };

  addMetaCell(kTypeColW, r->typeLbl);
  addMetaCell(kSizeColW, r->sizeLbl);
  addMetaCell(kModColW, r->modLbl);
  return r;
}

void FilesApp::FileListRow::bind(int index) {
  boundIndex = index;
  if (index < 0 || index >= static_cast<int>(app->m_filtered.size())) return;
  const auto& e = app->m_entries[static_cast<qsizetype>(app->m_filtered[static_cast<std::size_t>(index)])];
  const bool sel = app->isSelectedPath(e.path);
  const bool cut = app->isCutPath(e.path);
  const bool focusedCursor = (index == app->m_cursorIdx && !sel);

  root->setBackgroundRole(sel ? ColorRole::SurfaceHigh : ColorRole::Transparent);
  root->setHoverRole(sel ? ColorRole::SurfaceHigh : ColorRole::Surface);
  root->setBorder(focusedCursor ? ColorRole::BorderStrong : ColorRole::Transparent,
                  focusedCursor ? Tokens::Border::Hairline : 0.0);
  root->setOpacity(cut ? 0.48 : (e.isHidden ? 0.62 : 1.0));

  checkIc->setVisibleInLayout(app->m_selectMode);
  if (app->m_selectMode) {
    checkIc->setColorRole(sel ? ColorRole::Accent : ColorRole::TextMuted);
  }

  const int icPx = static_cast<int>(std::lround(Tokens::ControlSize::Lg * app->m_zoom));
  iconImg->setFixedSize(icPx, icPx);
  QImage img;
  if (e.hasThumb) {
    if (!ThumbnailPool::instance().tryGet(e.path, 48, img)) {
      app->requestThumbForView(e.path, 256, false);
    }
  }
  if (img.isNull()) img = app->resolveEntryIcon(e, std::max(64, icPx * 2));
  iconImg->setImage(img);

  nameLbl->setFontSize(static_cast<int>(std::lround(static_cast<double>(Tokens::Type::BodySm) * std::clamp(app->m_zoom, 0.85, 1.25))));
  nameLbl->setFontWeight(sel ? QFont::Medium : QFont::Normal);
  nameLbl->setItalic(e.isSymlink);
  nameLbl->setColorRole(e.isBrokenSymlink ? ColorRole::Danger : ColorRole::Text);
  nameLbl->setText(e.isSymlink ? (e.name + QStringLiteral(" →")) : e.name);
  typeLbl->setText(!e.origPath.isEmpty() && (!app->m_filterQuery.isEmpty() || app->m_currentDir == recentVirtualPath())
                       ? lerp::files::formatFolderTitle(e.origPath)
                       : e.typeText);
  sizeLbl->setText(e.sizeText);
  modLbl->setText(e.modifiedText);
}

// Recycled Grid View Tile
std::unique_ptr<VirtualRow> FilesApp::FileGridTile::create(FilesApp* app, QQuickItem* parent) {
  auto r = std::make_unique<FileGridTile>();
  r->app = app;
  r->root = new FlexItem(FlexDirection::Column, parent);
  r->root->setClip(true);
  r->root->setPadding(Tokens::Space::Sm, Tokens::Space::Xs);
  r->root->setSpacing(Tokens::Space::Xs);
  r->root->setAlign(FlexAlign::Center);
  r->root->setJustify(FlexJustify::Start);
  r->root->setRadius(Tokens::Radius::Lg);
  r->root->setOnClickEx([row = r.get()](Qt::KeyboardModifiers mods, Qt::MouseButton btn) {
    if (row->boundIndex >= 0) row->app->onRowClicked(row->boundIndex, mods, btn);
  });
  r->root->setOnDoubleClick([row = r.get()]() {
    if (row->boundIndex >= 0) row->app->activateRow(row->boundIndex);
  });
  r->root->setOnContextMenu([row = r.get()](QPointF pos) {
    if (row->boundIndex >= 0) {
      row->app->selectForContextMenu(row->boundIndex);
      row->app->openItemMenu(row->boundIndex, pos);
    }
  });
  r->root->setOnDragStart([row = r.get()]() {
    return row->boundIndex >= 0 ? row->app->makeDragPayloadForRow(row->boundIndex) : DragPayload{};
  });
  r->root->setOnDragFinished([row = r.get()](Qt::DropAction act) {
    if (act == Qt::MoveAction) row->app->reloadDir();
  });
  r->root->setOnDrop(
      [row = r.get()](const QList<QUrl>& urls, Qt::DropAction act) {
        if (row->boundIndex >= 0) row->app->handleDropOnRow(row->boundIndex, urls, act);
      },
      [row = r.get()](const QList<QUrl>& urls) {
        return row->boundIndex >= 0 && row->app->canDropOnRow(row->boundIndex, urls);
      });

  r->iconImg = new ImageView();
  r->iconImg->setFit(ImageFit::Contain);
  r->iconImg->setFixedSize(64.0, 64.0);
  r->root->addChild(r->iconImg, 0.0);

  r->nameLbl = new Label();
  r->nameLbl->setFontSize(Tokens::Type::Label);
  r->nameLbl->setColorRole(ColorRole::Text);
  r->nameLbl->setTextAlign(TextAlign::Center);
  r->nameLbl->setWrap(true);
  r->nameLbl->setMaxLines(3);
  r->nameLbl->setElide(TextElide::None);
  r->nameLbl->setFixedWidth(96.0);
  r->root->addChild(r->nameLbl, 0.0);
  return r;
}

void FilesApp::FileGridTile::bind(int index) {
  boundIndex = index;
  if (index < 0 || index >= static_cast<int>(app->m_filtered.size())) return;
  const auto& e = app->m_entries[static_cast<qsizetype>(app->m_filtered[static_cast<std::size_t>(index)])];
  const bool sel = app->isSelectedPath(e.path);
  const bool cut = app->isCutPath(e.path);
  const bool focusedCursor = (index == app->m_cursorIdx && !sel);

  root->setBackgroundRole(sel ? ColorRole::SurfaceHigh : ColorRole::Transparent);
  root->setHoverRole(sel ? ColorRole::SurfaceHigh : ColorRole::Surface);
  root->setBorder(focusedCursor ? ColorRole::BorderStrong : ColorRole::Transparent,
                  focusedCursor ? Tokens::Border::Hairline : 0.0);
  root->setOpacity(cut ? 0.48 : (e.isHidden ? 0.62 : 1.0));

  const auto gm = gridMetricsForZoom(app->m_zoom);
  const qreal icDim = gm.iconDim;
  const qreal textW = gm.textW;
  const int fontPx = static_cast<int>(std::lround(static_cast<double>(Tokens::Type::Label) * std::clamp(app->m_zoom, 0.90, 1.20)));
  const QFont::Weight weight = sel ? QFont::Medium : QFont::Normal;

  iconImg->setFixedSize(icDim, icDim);
  QImage img;
  if (e.hasThumb) {
    if (!ThumbnailPool::instance().tryGet(e.path, 128, img)) {
      app->requestThumbForView(e.path, 256, false);
    }
  }
  if (img.isNull()) img = app->resolveEntryIcon(e, std::max(128, static_cast<int>(icDim * 2)));
  iconImg->setImage(img);

  nameLbl->setFontSize(fontPx);
  nameLbl->setFontWeight(weight);
  nameLbl->setItalic(e.isSymlink);
  nameLbl->setColorRole(e.isBrokenSymlink ? ColorRole::Danger : ColorRole::Text);
  nameLbl->setFixedWidth(textW);
  const QString disp = e.isSymlink ? (e.name + QStringLiteral(" →")) : e.name;
  nameLbl->setText(formatWrappedFilename(disp, fontPx, textW, 3, weight));
}

// Recycled Miller Column Row & Split Pane Row
std::unique_ptr<VirtualRow> FilesApp::CompactDirRow::create(FilesApp* app, int slot, QQuickItem* parent) {
  auto r = std::make_unique<CompactDirRow>();
  r->app = app;
  r->colSlot = slot;
  r->root = new FlexItem(FlexDirection::Row, parent);
  r->root->setPadding(Tokens::Space::None, Tokens::Space::Sm + Tokens::Space::Xxs);
  r->root->setSpacing(Tokens::Space::Sm);
  r->root->setAlign(FlexAlign::Center);
  r->root->setRadius(Tokens::Radius::Md);
  r->root->setOnClickEx([row = r.get()](Qt::KeyboardModifiers, Qt::MouseButton btn) {
    if (row->boundIndex < 0) return;
    if (btn == Qt::MiddleButton) {
      if (const auto* ep = row->app->entryForCompactSlot(row->colSlot, row->boundIndex)) {
        if (ep->isDir) row->app->openNewTab(ep->path, false);
      }
      return;
    }
    row->app->onCompactRowClicked(row->colSlot, row->boundIndex);
  });
  r->root->setOnDoubleClick([row = r.get()]() {
    if (row->boundIndex >= 0) row->app->onCompactRowActivated(row->colSlot, row->boundIndex);
  });
  r->root->setOnDragStart([row = r.get()]() {
    if (row->boundIndex < 0) return DragPayload{};
    return row->app->makeDragPayloadForEntry(row->app->entryForCompactSlot(row->colSlot, row->boundIndex));
  });
  r->root->setOnDragFinished([row = r.get()](Qt::DropAction act) {
    if (act == Qt::MoveAction) row->app->reloadDir();
  });
  r->root->setOnDrop(
      [row = r.get()](const QList<QUrl>& urls, Qt::DropAction act) {
        if (row->boundIndex < 0) return;
        if (const auto* ep = row->app->entryForCompactSlot(row->colSlot, row->boundIndex); ep && ep->isDir) {
          row->app->handleDroppedUrls(urls, ep->path, act);
        }
      },
      [row = r.get()](const QList<QUrl>& urls) {
        if (row->boundIndex < 0) return false;
        const auto* ep = row->app->entryForCompactSlot(row->colSlot, row->boundIndex);
        return ep && ep->isDir && row->app->canDropIntoDir(ep->path, urls);
      });
  r->root->setOnContextMenu([row = r.get()](QPointF pos) {
    if (row->boundIndex < 0) return;
    row->app->openCompactItemMenu(row->colSlot, row->boundIndex, pos);
  });

  r->iconImg = new ImageView();
  r->iconImg->setFit(ImageFit::Contain);
  r->iconImg->setFixedSize(Tokens::ControlSize::Xs, Tokens::ControlSize::Xs);
  r->root->addChild(r->iconImg, 0.0);

  r->nameLbl = new Label();
  r->nameLbl->setFontSize(Tokens::Type::BodySm);
  r->nameLbl->setColorRole(ColorRole::Text);
  r->nameLbl->setElide(TextElide::Right);
  r->root->addChild(r->nameLbl, 1.0);

  r->chevIc = new Icon();
  r->chevIc->setIcon(IconId::ChevR);
  r->chevIc->setSize(12.0);
  r->chevIc->setColorRole(ColorRole::TextMuted);
  r->root->addChild(r->chevIc, 0.0);
  return r;
}

void FilesApp::CompactDirRow::bind(int index) {
  boundIndex = index;
  const lerp::files::FileEntry* ep = app->entryForCompactSlot(colSlot, index);
  if (!ep) return;
  const auto& e = *ep;

  bool sel = false;
  if (colSlot == 0) sel = (e.path == app->m_currentDir);
  else if (colSlot == 1) sel = app->isSelectedPath(e.path);
  else if (colSlot == 2) sel = (e.path == app->m_millerChildSelected);
  else if (colSlot == 3) sel = (e.path == app->m_splitSelectedPath);

  root->setBackgroundRole(sel ? ColorRole::SurfaceHigh : ColorRole::Transparent);
  root->setHoverRole(sel ? ColorRole::SurfaceHigh : ColorRole::Surface);
  const bool cut = app->isCutPath(e.path);
  root->setOpacity(cut ? 0.48 : (e.isHidden ? 0.62 : 1.0));
  nameLbl->setItalic(e.isSymlink);
  nameLbl->setColorRole(e.isBrokenSymlink ? ColorRole::Danger : ColorRole::Text);

  iconImg->setImage(app->resolveEntryIcon(e, 48));
  nameLbl->setFontWeight(sel ? QFont::Medium : QFont::Normal);
  nameLbl->setText(e.name);
  chevIc->setVisibleInLayout(e.isDir && colSlot < 3);
}

void FilesApp::buildMainViews(FlexItem* mainCanvas) {
  // List Column Headers (left-aligned labels + native vertical dividers)
  m_listHeaderRow = new FlexItem(FlexDirection::Row);
  m_listHeaderRow->setPadding(Tokens::Space::None, Tokens::Space::Md + Tokens::Space::Xxs);
  m_listHeaderRow->setSpacing(Tokens::Space::None);
  m_listHeaderRow->setAlign(FlexAlign::Center);
  m_listHeaderRow->setFixedHeight(Tokens::ControlSize::Lg + Tokens::Space::Xxs);

  auto makeHeaderCell = [this](const char* title, SortKey key, qreal width, qreal grow, bool withLeftDiv, Label*& outLbl) {
    if (withLeftDiv) {
      auto* div = new Divider(true);
      div->setImplicitHeight(Tokens::Space::Lg);
      div->setHeight(Tokens::Space::Lg);
      m_listHeaderRow->addChild(div, 0.0);
    }
    auto* cell = new FlexItem(FlexDirection::Row);
    cell->setPadding(Tokens::Space::None, withLeftDiv ? (Tokens::Space::Sm + Tokens::Space::Xxs) : Tokens::Space::Sm);
    cell->setAlign(FlexAlign::Center);
    cell->setFixedHeight(Tokens::ControlSize::Md);
    cell->setRadius(Tokens::Radius::Sm);
    cell->setHoverRole(ColorRole::Surface);
    if (width > 0.0) cell->setFixedWidth(width);
    cell->setOnClick([this, key]() { toggleSort(key); });

    outLbl = new Label();
    outLbl->setText(QString::fromUtf8(title));
    outLbl->setFontSize(Tokens::Type::BodySm);
    outLbl->setFontWeight(QFont::Medium);
    outLbl->setColorRole(ColorRole::Text);
    outLbl->setTextAlign(TextAlign::Start);
    cell->addChild(outLbl, 1.0);
    m_listHeaderRow->addChild(cell, grow);
  };

  makeHeaderCell("Name", SortKey::Name, 0.0, 1.0, false, m_hdrNameLbl);
  makeHeaderCell("Type", SortKey::Type, kTypeColW, 0.0, true, m_hdrTypeLbl);
  makeHeaderCell("Size", SortKey::Size, kSizeColW, 0.0, true, m_hdrSizeLbl);
  makeHeaderCell("Modified", SortKey::Modified, kModColW, 0.0, true, m_hdrModLbl);
  mainCanvas->addChild(m_listHeaderRow, 0.0);

  m_listHeaderSepWrap = new FlexItem(FlexDirection::Row);
  m_listHeaderSepWrap->setPadding(Tokens::Space::None, Tokens::Space::Md + Tokens::Space::Xxs);
  m_listHeaderSepWrap->addChild(new Divider(false), 1.0);
  mainCanvas->addChild(m_listHeaderSepWrap, 0.0);

  // Native StatusPage Empty / Filtered State
  m_emptyState = new StatusPage();
  m_emptyState->setCompact(true);
  m_emptyState->setIcon(IconId::Folder, ColorRole::TextMuted);
  m_emptyState->setTitle(QStringLiteral("This Folder is Empty"));
  m_emptyState->setVisible(false);
  m_emptyState->setOnContextMenu([this](QPointF pos) { openCurrentFolderMenuAt(pos, false); });
  mainCanvas->addChild(m_emptyState, 1.0);

  // Spacious 52px VirtualList
  m_listView = new VirtualList();
  m_listView->setRowHeight(Tokens::ControlSize::RowSpacious);
  m_listView->setSpacing(Tokens::Space::Xxs);
  m_listView->setRowFactory([this](QQuickItem* p) { return FileListRow::create(this, p); });
  m_listView->setOnBackgroundClick([this]() { clearSelection(); });
  m_listView->setOnBackgroundContextMenu([this](QPointF pos) { openCurrentFolderMenuAt(pos, false); });
  mainCanvas->addChild(m_listView, 1.0);

  // Zoomable VirtualGrid (proportioned cells + up to 3 wrapped filename lines)
  m_gridView = new VirtualGrid();
  const auto initGrid = gridMetricsForZoom(m_zoom);
  m_gridView->setCellSize(initGrid.cellW, initGrid.cellH);
  m_gridView->setSpacing(Tokens::Space::Sm);
  m_gridView->setPadding(Tokens::Space::Md);
  m_gridView->setCellFactory([this](QQuickItem* p) { return FileGridTile::create(this, p); });
  m_gridView->setOnBackgroundClick([this]() { clearSelection(); });
  m_gridView->setOnBackgroundContextMenu([this](QPointF pos) { openCurrentFolderMenuAt(pos, false); });
  m_gridView->setVisible(false);
  mainCanvas->addChild(m_gridView, 1.0);

  // Miller Columns View (Parent | Current | Selected Subfolder)
  m_columnsWrap = new FlexItem(FlexDirection::Row);
  m_columnsWrap->setVisibleInLayout(false);
  for (int i = 0; i < 3; ++i) {
    if (i > 0) m_columnsWrap->addChild(new Divider(true), 0.0);
    auto* col = new VirtualList();
    col->setRowHeight(Tokens::ControlSize::RowDefault);
    col->setSpacing(Tokens::Space::Xxs);
    col->setRowFactory([this, i](QQuickItem* p) { return CompactDirRow::create(this, i, p); });
    m_columnsWrap->addChild(col, 1.0);
    m_millerCols[i] = col;
  }
  mainCanvas->addChild(m_columnsWrap, 1.0);
}

QImage FilesApp::resolveEntryIcon(const lerp::files::FileEntry& e, int dim) {
  QString mimeIc;
  QString genericIc;
  if (!e.isDir) {
    const int dot = e.name.lastIndexOf(QLatin1Char('.'));
    if (dot > 0 && dot + 1 < e.name.size()) {
      const std::string ext = e.name.mid(dot + 1).toLower().toStdString();
      auto it = m_extIconCache.find(ext);
      if (it != m_extIconCache.end()) {
        mimeIc = it->second.first;
        genericIc = it->second.second;
      } else {
        const QMimeType mt = m_mimeDb.mimeTypeForFile(e.path, QMimeDatabase::MatchExtension);
        mimeIc = mt.iconName();
        genericIc = mt.genericIconName();
        if (m_extIconCache.size() > 512) m_extIconCache.clear();
        m_extIconCache.emplace(ext, std::make_pair(mimeIc, genericIc));
      }
    } else {
      const QMimeType mt = m_mimeDb.mimeTypeForFile(e.path, QMimeDatabase::MatchExtension);
      mimeIc = mt.iconName();
      genericIc = mt.genericIconName();
    }
  }
  return IconThemeCache::instance().iconFor(e.isDir, e.path, mimeIc, genericIc, dim);
}

void FilesApp::requestThumbForView(const QString& path, int dim, bool priority) {
  if (ThumbnailPool::instance().isKnownFailed(path)) return;
  const std::uint64_t gen = m_async->scanGen.load(std::memory_order_acquire);
  ThumbnailPool::instance().request(this, path, dim, priority, [this, gen](const QImage& img) {
    if (!img.isNull() && m_async->scanGen.load(std::memory_order_acquire) == gen) {
      refreshAllViews();
    }
  });
}

void FilesApp::loadMillerParentAsync() {
  const QString dir = m_currentDir;
  if (isVirtualDir(dir) || dir == QStringLiteral("/") || dir == m_millerParentForDir) return;
  const bool showHidden = m_showHidden;
  const std::uint64_t gen = m_async->scanGen.load(std::memory_order_acquire);
  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, dir, showHidden, gen]() {
    QVector<lerp::files::FileEntry> parentEntries;
    QDir pd(dir);
    if (pd.cdUp()) {
      parentEntries = lerp::files::scanDirectorySync(pd.absolutePath(), showHidden, false, nullptr);
      std::sort(parentEntries.begin(), parentEntries.end(),
                [](const lerp::files::FileEntry& a, const lerp::files::FileEntry& b) {
                  if (a.isDir != b.isDir) return a.isDir;
                  return naturalCompare(a.name, b.name) < 0;
                });
    }
    UiDispatcher<FilesApp>::post(disp, [disp, async, parentEntries = std::move(parentEntries), dir, gen]() mutable {
      FilesApp* self = disp->owner.data();
      if (!self || async->scanGen.load(std::memory_order_acquire) != gen) return;
      self->m_millerParentEntries = std::move(parentEntries);
      self->m_millerParentForDir = dir;
      if (self->m_millerCols[0]) {
        self->m_millerCols[0]->setCount(static_cast<int>(self->m_millerParentEntries.size()));
      }
    });
  }).detach();
}

void FilesApp::updateViewportVisibility() {
  const bool empty = m_filtered.empty();
  const bool isList = (m_viewMode == ViewMode::List);
  const bool isGrid = (m_viewMode == ViewMode::Grid);
  const bool isCols = (m_viewMode == ViewMode::Columns);
  m_listHeaderRow->setVisibleInLayout(isList);
  m_listHeaderSepWrap->setVisibleInLayout(isList);
  if (m_emptyState) {
    const bool showEmpty = empty && !isCols;
    m_emptyState->setVisible(showEmpty);
    if (showEmpty) {
      if (!m_filterQuery.isEmpty()) {
        m_emptyState->setIcon(IconId::Search, ColorRole::TextMuted);
        m_emptyState->setTitle(QStringLiteral("No Matching Items"));
        m_emptyState->setDescription(QStringLiteral("No files or folders match \"%1\".").arg(m_filterQuery));
        m_emptyState->setPrimaryAction(QStringLiteral("Clear Search"), [this]() {
          clearSearchPreservingSelection();
        });
      } else if (isTrashDir()) {
        m_emptyState->setIcon(IconId::Trash, ColorRole::TextMuted);
        m_emptyState->setTitle(QStringLiteral("Trash is Empty"));
        m_emptyState->setDescription(QStringLiteral("Deleted items will appear here."));
        m_emptyState->setPrimaryAction(QString(), nullptr);
      } else if (m_currentDir == recentVirtualPath()) {
        m_emptyState->setIcon(IconId::History, ColorRole::TextMuted);
        m_emptyState->setTitle(QStringLiteral("No Recent Files"));
        m_emptyState->setDescription(QStringLiteral("Files you open will appear here for quick access."));
        m_emptyState->setPrimaryAction(QString(), nullptr);
      } else {
        m_emptyState->setIcon(IconId::Folder, ColorRole::TextMuted);
        m_emptyState->setTitle(QStringLiteral("This Folder is Empty"));
        m_emptyState->setDescription(QStringLiteral("Drop files here or create a new folder to get started."));
        m_emptyState->setPrimaryAction(QStringLiteral("New Folder"), [this]() { promptNewFolder(); });
      }
    }
  }
  m_listView->setVisible(!empty && isList);
  m_gridView->setVisible(!empty && isGrid);
  m_columnsWrap->setVisibleInLayout(isCols);
  m_win->relayoutIfDirty(false);
}

void FilesApp::applyFilterAndSort() {
  m_filtered.clear();
  m_filtered.reserve(static_cast<std::size_t>(m_entries.size()));

  // Multi-word token matching
  const QStringList tokens = m_filterQuery.isEmpty()
      ? QStringList()
      : m_filterQuery.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);

  for (qsizetype i = 0; i < m_entries.size(); ++i) {
    const auto& e = m_entries[i];
    if (!tokens.isEmpty()) {
      bool allMatch = true;
      for (const QString& tok : tokens) {
        if (!e.name.contains(tok, Qt::CaseInsensitive)) {
          allMatch = false;
          break;
        }
      }
      if (!allMatch) continue;
    }
    m_filtered.push_back(static_cast<int>(i));
  }

  if (m_currentDir != recentVirtualPath()) {
    std::sort(m_filtered.begin(), m_filtered.end(), [this](int ia, int ib) {
      const auto& a = m_entries[ia];
      const auto& b = m_entries[ib];
      if (m_foldersFirst && a.isDir != b.isDir) return a.isDir;
      int cmp = 0;
      switch (m_sortKey) {
      case SortKey::Name:
        cmp = naturalCompare(a.name, b.name);
        break;
      case SortKey::Type:
        if (a.isDir != b.isDir) {
          cmp = a.isDir ? -1 : 1;
        } else {
          cmp = naturalCompare(a.typeText, b.typeText);
        }
        break;
      case SortKey::Size:
        cmp = (a.sizeBytes < b.sizeBytes) ? -1 : (a.sizeBytes > b.sizeBytes ? 1 : 0);
        break;
      case SortKey::Modified:
        cmp = (a.modifiedMs < b.modifiedMs) ? -1 : (a.modifiedMs > b.modifiedMs ? 1 : 0);
        break;
      }
      if (cmp == 0) cmp = naturalCompare(a.name, b.name);
      return m_sortAsc ? (cmp < 0) : (cmp > 0);
    });
  }

  auto sortTxt = [this](const char* base, SortKey k) {
    if (m_sortKey != k) return QString::fromUtf8(base);
    return (m_sortAsc ? QStringLiteral("↑ ") : QStringLiteral("↓ ")) + QString::fromUtf8(base);
  };
  m_hdrNameLbl->setText(sortTxt("Name", SortKey::Name));
  m_hdrTypeLbl->setText(sortTxt("Type", SortKey::Type));
  m_hdrSizeLbl->setText(sortTxt("Size", SortKey::Size));
  m_hdrModLbl->setText(sortTxt("Modified", SortKey::Modified));

  const int cnt = static_cast<int>(m_filtered.size());
  if (cnt == 0) {
    m_cursorIdx = -1;
    m_anchorIdx = -1;
  } else {
    if (m_cursorIdx >= cnt) m_cursorIdx = cnt - 1;
    if (m_anchorIdx >= cnt) m_anchorIdx = cnt - 1;
  }

  updateViewportVisibility();
  m_listView->setCount(cnt);
  m_gridView->setCount(cnt);
  if (m_millerCols[0]) m_millerCols[0]->setCount(static_cast<int>(m_millerParentEntries.size()));
  if (m_millerCols[1]) m_millerCols[1]->setCount(cnt);
  updateStatusLabel();
}

void FilesApp::refreshAllViews() {
  m_listView->refreshVisible();
  m_gridView->refreshVisible();
  for (auto* c : m_millerCols) {
    if (c) c->refreshVisible();
  }
  if (m_splitListView && m_splitPaneOpen) m_splitListView->refreshVisible();
}

const lerp::files::FileEntry* FilesApp::entryForCompactSlot(int slot, int idx) const {
  if (slot == 0) {
    if (idx < 0 || idx >= m_millerParentEntries.size()) return nullptr;
    return &m_millerParentEntries[idx];
  }
  if (slot == 1) {
    if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return nullptr;
    return &m_entries[m_filtered[static_cast<std::size_t>(idx)]];
  }
  if (slot == 2) {
    if (idx < 0 || idx >= m_millerChildEntries.size()) return nullptr;
    return &m_millerChildEntries[idx];
  }
  if (slot == 3) {
    if (idx < 0 || idx >= m_splitEntries.size()) return nullptr;
    return &m_splitEntries[idx];
  }
  return nullptr;
}

void FilesApp::onCompactRowClicked(int slot, int idx) {
  const auto* ep = entryForCompactSlot(slot, idx);
  if (!ep) return;
  if (slot == 0) {
    if (ep->isDir) navigateTo(ep->path, true);
  } else if (slot == 1) {
    selectRow(idx);
  } else if (slot == 2) {
    m_millerChildSelected = ep->path;
    m_selectedPath = ep->path;
    if (m_millerCols[2]) m_millerCols[2]->refreshVisible();
    updatePreviewPaneForEntry(*ep);
  } else if (slot == 3) {
    m_splitSelectedPath = ep->path;
    if (m_splitListView) m_splitListView->refreshVisible();
    updatePreviewPaneForEntry(*ep);
  }
}

void FilesApp::onCompactRowActivated(int slot, int idx) {
  const auto* ep = entryForCompactSlot(slot, idx);
  if (!ep) return;
  if (slot == 3) {
    if (ep->isDir) loadSplitDir(ep->path);
    else lerp::files::gio::launchPath(ep->path.toStdString());
    return;
  }
  if (ep->isDir) navigateTo(ep->path, true);
  else lerp::files::gio::launchPath(ep->path.toStdString());
}

void FilesApp::loadMillerChild(const QString& dirPath) {
  const bool showHidden = m_showHidden;
  const std::uint64_t gen = m_async->scanGen.load(std::memory_order_acquire);
  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, dirPath, showHidden, gen]() {
    QVector<lerp::files::FileEntry> entries = lerp::files::scanDirectorySync(dirPath, showHidden, false, nullptr);
    std::sort(entries.begin(), entries.end(), [](const lerp::files::FileEntry& a, const lerp::files::FileEntry& b) {
      if (a.isDir != b.isDir) return a.isDir;
      return naturalCompare(a.name, b.name) < 0;
    });
    UiDispatcher<FilesApp>::post(disp, [disp, async, entries = std::move(entries), gen]() mutable {
      FilesApp* self = disp->owner.data();
      if (!self || async->scanGen.load(std::memory_order_acquire) != gen) return;
      self->m_millerChildEntries = std::move(entries);
      if (self->m_millerCols[2]) {
        self->m_millerCols[2]->setCount(static_cast<int>(self->m_millerChildEntries.size()));
      }
    });
  }).detach();
}

// View Mode / Zoom / Toggles
void FilesApp::setViewMode(ViewMode m) {
  if (m_viewMode == m) return;
  m_viewMode = m;
  const bool isList = (m == ViewMode::List);
  const bool isGrid = (m == ViewMode::Grid);
  const bool isCols = (m == ViewMode::Columns);
  updateViewportVisibility();
  syncViewToggleVisuals();
  m_win->relayoutIfDirty(true);
  if (!m_filtered.empty()) {
    if (isList) Motion::fadeIn(m_listView, 140, 0.994);
    else if (isGrid) Motion::fadeIn(m_gridView, 140, 0.994);
  }
  if (isCols) {
    Motion::fadeIn(m_columnsWrap, 140, 0.994);
    loadMillerParentAsync();
  }
  refreshAllViews();
  savePreferences();
}

void FilesApp::syncViewToggleVisuals() {
  if (m_viewToggleBtn) {
    // Toolbar button shows the alternate view icon to toggle to.
    m_viewToggleBtn->setIcon(m_viewMode == ViewMode::Grid ? IconId::ListView : IconId::Grid);
  }
  if (m_searchToggleBtn) {
    m_searchToggleBtn->setActive(m_searchBarOpen);
  }
}

void FilesApp::setZoom(double z) {
  m_zoom = std::clamp(z, 0.65, 1.80);
  m_listView->setRowHeight(std::lround(Tokens::ControlSize::RowSpacious * m_zoom));
  const auto gm = gridMetricsForZoom(m_zoom);
  m_gridView->setCellSize(gm.cellW, gm.cellH);
  refreshAllViews();
  savePreferences();
}

void FilesApp::toggleHidden() {
  m_showHidden = !m_showHidden;
  reloadDir();
  if (m_splitPaneOpen && !m_splitDir.isEmpty()) loadSplitDir(m_splitDir);
  savePreferences();
}

void FilesApp::toggleSelectMode() {
  m_selectMode = !m_selectMode;
  if (!m_selectMode) m_multiSelected.clear();
  syncViewToggleVisuals();
  refreshAllViews();
}

void FilesApp::toggleSort(SortKey k) {
  if (m_sortKey == k) m_sortAsc = !m_sortAsc;
  else {
    m_sortKey = k;
    m_sortAsc = (k == SortKey::Name || k == SortKey::Type);
  }
  applyFilterAndSort();
  savePreferences();
}

} // namespace lerp::files
