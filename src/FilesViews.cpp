// Recycled List/Grid/Miller Column virtual rows, view builders, icon/thumbnail
// resolution, filtering/sorting, Miller column navigation, and view/zoom toggles.
#include "FilesApp.hpp"
#include "lerp/kit/UI.hpp"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <thread>
#include <utility>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::files {

// Recycled List View Row (52px spacious row, 36px icon, left-aligned columns)
std::unique_ptr<VirtualRow> FilesApp::FileListRow::create(FilesApp* app, QQuickItem* parent) {
  auto r = std::make_unique<FileListRow>();
  r->app = app;
  FileListRow* row = r.get();

  r->iconImg = new ImageView();
  r->iconImg->setFit(ImageFit::Contain);
  r->iconImg->setFixedSize(T::ControlSize::Lg, T::ControlSize::Lg);

  auto makeMetaCell = [](qreal width, Label*& outLbl) -> ui::Child {
    return ui::HStack()
        .fixedWidth(width)
        .padding(T::Space::None, T::Space::Sm + T::Space::Xxs)
        .align(FlexAlign::Center)
        .children(
            ui::Text()
                .ref(outLbl)
                .fontSize(T::Type::BodySm)
                .color(ColorRole::TextMuted)
                .align(TextAlign::Start)
                .elide(TextElide::Right)
                .grow(1.0));
  };

  ui::HStack(parent)
      .ref(r->root)
      .padding(T::Space::None, T::Space::Md + T::Space::Xxs)
      .spacing(T::Space::None)
      .align(FlexAlign::Center)
      .radius(T::Radius::Md)
      .also([row](FlexItem* f) {
        f->setOnClickEx([row](Qt::KeyboardModifiers mods, Qt::MouseButton btn) {
          if (row->boundIndex >= 0) row->app->onRowClicked(row->boundIndex, mods, btn);
        });
        f->setOnDoubleClick([row]() {
          if (row->boundIndex >= 0) row->app->activateRow(row->boundIndex);
        });
        f->setOnContextMenu([row](QPointF pos) {
          if (row->boundIndex >= 0) {
            row->app->selectForContextMenu(row->boundIndex);
            row->app->openItemMenu(row->boundIndex, pos);
          }
        });
        f->setOnDragStart([row]() {
          return row->boundIndex >= 0 ? row->app->makeDragPayloadForRow(row->boundIndex) : DragPayload{};
        });
        f->setOnDragFinished([row](Qt::DropAction act) {
          if (act == Qt::MoveAction) row->app->reloadDir();
        });
        f->setOnDrop(
            [row](const QList<QUrl>& urls, Qt::DropAction act) {
              if (row->boundIndex >= 0) row->app->handleDropOnRow(row->boundIndex, urls, act);
            },
            [row](const QList<QUrl>& urls) {
              return row->boundIndex >= 0 && row->app->canDropOnRow(row->boundIndex, urls);
            });
      })
      .children(
          // Column 1: Name (icon + filename)
          ui::HStack()
              .padding(T::Space::None, T::Space::Sm)
              .spacing(T::Space::Md)
              .align(FlexAlign::Center)
              .grow(1.0)
              .children(
                  ui::Icon(IconId::CircleCheck)
                      .ref(r->checkIc)
                      .iconSize(15.0)
                      .visible(false),
                  r->iconImg,
                  ui::Text()
                      .ref(r->nameLbl)
                      .fontSize(T::Type::BodySm)
                      .color(ColorRole::Text)
                      .elide(TextElide::Right)
                      .grow(1.0)),
          ui::Spacer(0.0).width(T::Border::Hairline),
          makeMetaCell(kTypeColW, r->typeLbl),
          ui::Spacer(0.0).width(T::Border::Hairline),
          makeMetaCell(kSizeColW, r->sizeLbl),
          ui::Spacer(0.0).width(T::Border::Hairline),
          makeMetaCell(kModColW, r->modLbl));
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

  if (app->m_snapTracker.catalogue && !e.isDir && e.modifiedMs == 0 && e.sizeText == QLatin1String("—")) {
    app->requestCatalogueMetadataForEntry(e);
  }

  const int icPx = static_cast<int>(std::lround(Tokens::ControlSize::Lg * app->m_zoom));
  iconImg->setFixedSize(icPx, icPx);
  QImage img;
  if (e.hasThumb) {
    if (!ThumbnailPool::instance().tryGet(e.path, 48, img)) {
      app->requestThumbForEntry(e, 256, false);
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
  FileGridTile* row = r.get();

  r->iconImg = new ImageView();
  r->iconImg->setFit(ImageFit::Contain);
  r->iconImg->setFixedSize(64.0, 64.0);

  ui::VStack(parent)
      .ref(r->root)
      .clip(true)
      .padding(T::Space::Sm, T::Space::Xs)
      .spacing(T::Space::Xs)
      .align(FlexAlign::Center)
      .justify(FlexJustify::Start)
      .radius(T::Radius::Lg)
      .also([row](FlexItem* f) {
        f->setOnClickEx([row](Qt::KeyboardModifiers mods, Qt::MouseButton btn) {
          if (row->boundIndex >= 0) row->app->onRowClicked(row->boundIndex, mods, btn);
        });
        f->setOnDoubleClick([row]() {
          if (row->boundIndex >= 0) row->app->activateRow(row->boundIndex);
        });
        f->setOnContextMenu([row](QPointF pos) {
          if (row->boundIndex >= 0) {
            row->app->selectForContextMenu(row->boundIndex);
            row->app->openItemMenu(row->boundIndex, pos);
          }
        });
        f->setOnDragStart([row]() {
          return row->boundIndex >= 0 ? row->app->makeDragPayloadForRow(row->boundIndex) : DragPayload{};
        });
        f->setOnDragFinished([row](Qt::DropAction act) {
          if (act == Qt::MoveAction) row->app->reloadDir();
        });
        f->setOnDrop(
            [row](const QList<QUrl>& urls, Qt::DropAction act) {
              if (row->boundIndex >= 0) row->app->handleDropOnRow(row->boundIndex, urls, act);
            },
            [row](const QList<QUrl>& urls) {
              return row->boundIndex >= 0 && row->app->canDropOnRow(row->boundIndex, urls);
            });
      })
      .children(
          r->iconImg,
          ui::Text()
              .ref(r->nameLbl)
              .fontSize(T::Type::Label)
              .color(ColorRole::Text)
              .align(TextAlign::Center)
              .wrap(true)
              .maxLines(3)
              .elide(TextElide::None)
              .fixedWidth(96.0));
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

  if (app->m_snapTracker.catalogue && !e.isDir && e.modifiedMs == 0 && e.sizeText == QLatin1String("—")) {
    app->requestCatalogueMetadataForEntry(e);
  }

  iconImg->setFixedSize(icDim, icDim);
  QImage img;
  if (e.hasThumb) {
    if (!ThumbnailPool::instance().tryGet(e.path, 128, img)) {
      app->requestThumbForEntry(e, 256, false);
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
  CompactDirRow* row = r.get();

  r->iconImg = new ImageView();
  r->iconImg->setFit(ImageFit::Contain);
  r->iconImg->setFixedSize(T::ControlSize::Xs, T::ControlSize::Xs);

  ui::HStack(parent)
      .ref(r->root)
      .padding(T::Space::None, T::Space::Sm + T::Space::Xxs)
      .spacing(T::Space::Sm)
      .align(FlexAlign::Center)
      .radius(T::Radius::Md)
      .also([row](FlexItem* f) {
        f->setOnClickEx([row](Qt::KeyboardModifiers, Qt::MouseButton btn) {
          if (row->boundIndex < 0) return;
          if (btn == Qt::MiddleButton) {
            if (const auto* ep = row->app->entryForCompactSlot(row->colSlot, row->boundIndex)) {
              if (ep->isDir) row->app->openNewTab(ep->path, false);
            }
            return;
          }
          row->app->onCompactRowClicked(row->colSlot, row->boundIndex);
        });
        f->setOnDoubleClick([row]() {
          if (row->boundIndex >= 0) row->app->onCompactRowActivated(row->colSlot, row->boundIndex);
        });
        f->setOnDragStart([row]() {
          if (row->boundIndex < 0) return DragPayload{};
          return row->app->makeDragPayloadForEntry(row->app->entryForCompactSlot(row->colSlot, row->boundIndex));
        });
        f->setOnDragFinished([row](Qt::DropAction act) {
          if (act == Qt::MoveAction) row->app->reloadDir();
        });
        f->setOnDrop(
            [row](const QList<QUrl>& urls, Qt::DropAction act) {
              if (row->boundIndex < 0) return;
              if (const auto* ep = row->app->entryForCompactSlot(row->colSlot, row->boundIndex); ep && ep->isDir) {
                row->app->handleDroppedUrls(urls, ep->path, act);
              }
            },
            [row](const QList<QUrl>& urls) {
              if (row->boundIndex < 0) return false;
              const auto* ep = row->app->entryForCompactSlot(row->colSlot, row->boundIndex);
              return ep && ep->isDir && row->app->canDropIntoDir(ep->path, urls);
            });
        f->setOnContextMenu([row](QPointF pos) {
          if (row->boundIndex < 0) return;
          row->app->openCompactItemMenu(row->colSlot, row->boundIndex, pos);
        });
      })
      .children(
          r->iconImg,
          ui::Text()
              .ref(r->nameLbl)
              .fontSize(T::Type::BodySm)
              .color(ColorRole::Text)
              .elide(TextElide::Right)
              .grow(1.0),
          ui::Icon(IconId::ChevR)
              .ref(r->chevIc)
              .iconSize(12.0)
              .color(ColorRole::TextMuted));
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
  auto makeHeaderCell = [this](const char* title, SortKey key, qreal width, qreal grow, bool withLeftDiv, Label*& outLbl) -> ui::Child {
    FlexItem* cell = ui::HStack()
        .padding(T::Space::None, withLeftDiv ? (T::Space::Sm + T::Space::Xxs) : T::Space::Sm)
        .align(FlexAlign::Center)
        .fixedHeight(T::ControlSize::Md)
        .radius(T::Radius::Sm)
        .hover(ColorRole::Surface)
        .also([width](FlexItem* f) {
          if (width > 0.0) f->setFixedWidth(width);
        })
        .onClick([this, key]() { toggleSort(key); })
        .children(
            ui::Text(QString::fromUtf8(title))
                .ref(outLbl)
                .font(T::Type::BodySm, QFont::Medium)
                .color(ColorRole::Text)
                .align(TextAlign::Start)
                .grow(1.0));
    return ui::Child(cell, grow);
  };

  // List Column Headers (left-aligned labels + native vertical dividers)
  mainCanvas->addChild(
      ui::HStack()
          .ref(m_listHeaderRow)
          .padding(T::Space::None, T::Space::Md + T::Space::Xxs)
          .spacing(T::Space::None)
          .align(FlexAlign::Center)
          .fixedHeight(T::ControlSize::Lg + T::Space::Xxs)
          .children(
              makeHeaderCell("Name", SortKey::Name, 0.0, 1.0, false, m_hdrNameLbl),
              ui::Divider(true).height(T::Space::Lg),
              makeHeaderCell("Type", SortKey::Type, kTypeColW, 0.0, true, m_hdrTypeLbl),
              ui::Divider(true).height(T::Space::Lg),
              makeHeaderCell("Size", SortKey::Size, kSizeColW, 0.0, true, m_hdrSizeLbl),
              ui::Divider(true).height(T::Space::Lg),
              makeHeaderCell("Modified", SortKey::Modified, kModColW, 0.0, true, m_hdrModLbl)),
      0.0);

  mainCanvas->addChild(
      ui::HStack()
          .ref(m_listHeaderSepWrap)
          .padding(T::Space::None, T::Space::Md + T::Space::Xxs)
          .children(ui::Divider(false).grow(1.0)),
      0.0);

  // Native StatusPage Empty / Filtered State
  mainCanvas->addChild(
      ui::StatusPage(QStringLiteral("This Folder is Empty"))
          .ref(m_emptyState)
          .compact(true)
          .icon(IconId::Folder, ColorRole::TextMuted)
          .visible(false)
          .also([this](StatusPage* sp) {
            sp->setOnContextMenu([this](QPointF pos) { openCurrentFolderMenuAt(pos, false); });
          }),
      1.0);

  // Spacious 52px VirtualList
  m_listView = new VirtualList();
  m_listView->setRowHeight(T::ControlSize::RowSpacious);
  m_listView->setSpacing(T::Space::Xxs);
  m_listView->setRowFactory([this](QQuickItem* p) { return FileListRow::create(this, p); });
  m_listView->setOnBackgroundClick([this]() { clearSelection(); });
  m_listView->setOnBackgroundContextMenu([this](QPointF pos) { openCurrentFolderMenuAt(pos, false); });
  mainCanvas->addChild(m_listView, 1.0);

  // Zoomable VirtualGrid (proportioned cells + up to 3 wrapped filename lines)
  m_gridView = new VirtualGrid();
  const auto initGrid = gridMetricsForZoom(m_zoom);
  m_gridView->setCellSize(initGrid.cellW, initGrid.cellH);
  m_gridView->setSpacing(T::Space::Sm);
  m_gridView->setPadding(T::Space::Md);
  m_gridView->setCellFactory([this](QQuickItem* p) { return FileGridTile::create(this, p); });
  m_gridView->setOnBackgroundClick([this]() { clearSelection(); });
  m_gridView->setOnBackgroundContextMenu([this](QPointF pos) { openCurrentFolderMenuAt(pos, false); });
  m_gridView->setVisible(false);
  mainCanvas->addChild(m_gridView, 1.0);

  // Miller Columns View (Parent | Current | Selected Subfolder)
  for (int i = 0; i < 3; ++i) {
    auto* col = new VirtualList();
    col->setRowHeight(T::ControlSize::RowDefault);
    col->setSpacing(T::Space::Xxs);
    col->setRowFactory([this, i](QQuickItem* p) { return CompactDirRow::create(this, i, p); });
    m_millerCols[i] = col;
  }
  mainCanvas->addChild(
      ui::HStack()
          .ref(m_columnsWrap)
          .visible(false)
          .children(
              ui::Child(m_millerCols[0], 1.0),
              ui::Divider(true),
              ui::Child(m_millerCols[1], 1.0),
              ui::Divider(true),
              ui::Child(m_millerCols[2], 1.0)),
      1.0);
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

namespace {

constexpr std::size_t kAsyncProjectionThreshold = 512;
constexpr qsizetype kAsyncSortThreshold = 2000;

void fillCachedFolderSizes(QVector<FileEntry>& entries, FilesApp::AsyncState& async) {
  std::lock_guard<std::mutex> lk(async.sizeCacheMu);
  for (auto& e : entries) {
    if (!e.isDir) continue;
    if (auto it = async.folderSizeCache.find(QFile::encodeName(e.path).toStdString());
        it != async.folderSizeCache.end()) {
      e.sizeBytes = it->second;
      e.sizeText = lerp::files::formatBytes(it->second);
    }
  }
}

std::unordered_map<QString, std::pair<std::size_t, std::uint64_t>> buildCatalogueLookup(
    const luciole::DirectoryEntries& srcEntries,
    const QVector<FileEntry>& converted,
    bool showHidden) {
  std::unordered_map<QString, std::pair<std::size_t, std::uint64_t>> lookup;
  if (!srcEntries.isCatalogue()) return lookup;
  lookup.reserve(static_cast<std::size_t>(converted.size()));
  qsizetype outIdx = 0;
  for (std::size_t i = 0; i < srcEntries.size() && outIdx < converted.size(); ++i) {
    const auto brief = srcEntries.brief(i);
    if (!showHidden && brief.hidden) continue;
    if (!srcEntries.known(i)) {
      lookup.emplace(converted[outIdx].path, std::make_pair(i, brief.id));
    }
    ++outIdx;
  }
  return lookup;
}

} // namespace

void FilesApp::requestThumbForView(const QString& path, int dim, bool priority) {
  m_thumbScheduler.request(path, dim, priority);
}

void FilesApp::requestThumbForEntry(const lerp::files::FileEntry& e, int dim, bool priority) {
  m_thumbScheduler.request(e.path, dim, priority, e.modifiedMs);
}

void FilesApp::requestCatalogueMetadataForEntry(const lerp::files::FileEntry& e) {
  if (!m_dirSession || !m_snapTracker.catalogue) return;
  if (const auto it = m_catalogueLookup.find(e.path); it != m_catalogueLookup.end()) {
    m_dirSession->requestMetadata(it->second.first, it->second.second, 0);
  }
}

void FilesApp::patchCatalogueFacts(const luciole::DirectorySnapshot& snap) {
  if (m_catalogueLookup.empty()) return;
  bool anyPatched = false;
  for (auto it = m_catalogueLookup.begin(); it != m_catalogueLookup.end();) {
    const std::size_t srcIdx = it->second.first;
    if (srcIdx < snap.entries.size()) {
      if (const auto* full = snap.entries.known(srcIdx)) {
        if (const auto rowIt = m_pathToEntryIdx.find(it->first);
            rowIt != m_pathToEntryIdx.end() && rowIt->second >= 0 && rowIt->second < m_entries.size()) {
          FileEntry patched = FileEngine::toFileEntry(*full);
          m_entries[rowIt->second] = patched;
          if (rowIt->second < m_baseEntries.size()) m_baseEntries[rowIt->second] = std::move(patched);
          anyPatched = true;
        }
        it = m_catalogueLookup.erase(it);
        continue;
      }
    }
    ++it;
  }
  if (anyPatched) {
    m_thumbScheduler.scheduleRefresh();
    if (!m_selectedPath.isEmpty()) updatePreviewPane();
  }
}

void FilesApp::updateCataloguePolicy() {
  if (!m_dirSession) return;
  const bool allowCatalogue = (m_sortKey == SortKey::Name) && !m_searchBarOpen && !isVirtualDir(m_currentDir);
  m_dirSession->setCatalogueEnabled(allowCatalogue);
}

void FilesApp::rebuildPathIndex() {
  m_pathToEntryIdx.clear();
  m_pathToEntryIdx.reserve(static_cast<std::size_t>(m_entries.size()));
  for (qsizetype i = 0; i < m_entries.size(); ++i) {
    m_pathToEntryIdx.emplace(m_entries[i].path, static_cast<int>(i));
  }
}

const lerp::files::FileEntry* FilesApp::findEntryByPath(const QString& path) const {
  const auto it = m_pathToEntryIdx.find(path);
  if (it == m_pathToEntryIdx.end() || it->second < 0 || it->second >= m_entries.size()) return nullptr;
  return &m_entries[it->second];
}

lerp::files::FileEntry* FilesApp::findEntryByPath(const QString& path) {
  const auto it = m_pathToEntryIdx.find(path);
  if (it == m_pathToEntryIdx.end() || it->second < 0 || it->second >= m_entries.size()) return nullptr;
  return &m_entries[it->second];
}

void FilesApp::scheduleDirectoryProjection(const luciole::DirectorySnapshot& snap) {
  const std::uint64_t projGen = m_async->projectionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  const bool showHidden = m_showHidden;
  const bool fillLocalSizes = !isVirtualDir(m_currentDir) && !isRemoteDir();
  const bool skipSort = (m_currentDir == recentVirtualPath());
  const QString filterQuery = m_filterQuery;
  const SortKey sortKey = m_sortKey;
  const bool sortAsc = m_sortAsc;
  const bool foldersFirst = m_foldersFirst;
  const bool isReady = (snap.status == luciole::DirectoryStatus::Ready);
  const bool isIncremental = snap.incrementalResults;
  const std::uint64_t snapGen = snap.generation;
  const std::size_t snapCount = snap.entries.size();
  const bool isCatalogue = snap.entries.isCatalogue();

  if (snapCount <= kAsyncProjectionThreshold) {
    QVector<FileEntry> entries = FileEngine::toFileEntries(snap.entries, showHidden);
    if (fillLocalSizes) fillCachedFolderSizes(entries, *m_async);
    auto lookup = buildCatalogueLookup(snap.entries, entries, showHidden);
    std::vector<int> filtered = computeFilteredSortedIndices(
        entries, filterQuery, sortKey, sortAsc, foldersFirst, skipSort);
    applyProjectedDirectory(std::move(entries), std::move(filtered), isReady, isIncremental,
                            snapGen, snapCount, isCatalogue, std::move(lookup));
    return;
  }

  // Huge directory (> 512 entries): run immutable DirectoryEntries -> FileEntry conversion
  // and precomputed-key sort off the main thread so the UI stays responsive.
  luciole::DirectoryEntries immutableEntries = snap.entries;
  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, immutableEntries = std::move(immutableEntries), showHidden, fillLocalSizes,
               filterQuery, sortKey, sortAsc, foldersFirst, skipSort, isReady, isIncremental,
               snapGen, snapCount, isCatalogue, projGen]() mutable {
    if (!disp->alive.load(std::memory_order_acquire) ||
        async->projectionGen.load(std::memory_order_acquire) != projGen) {
      return;
    }
    QVector<FileEntry> entries = FileEngine::toFileEntries(immutableEntries, showHidden);
    if (async->projectionGen.load(std::memory_order_acquire) != projGen) return;
    if (fillLocalSizes) fillCachedFolderSizes(entries, *async);
    auto lookup = buildCatalogueLookup(immutableEntries, entries, showHidden);
    if (async->projectionGen.load(std::memory_order_acquire) != projGen) return;
    std::vector<int> filtered = computeFilteredSortedIndices(
        entries, filterQuery, sortKey, sortAsc, foldersFirst, skipSort);
    if (async->projectionGen.load(std::memory_order_acquire) != projGen) return;

    UiDispatcher<FilesApp>::post(
        disp,
        [disp, async, entries = std::move(entries), filtered = std::move(filtered), isReady, isIncremental,
         snapGen, snapCount, isCatalogue, lookup = std::move(lookup), projGen]() mutable {
          FilesApp* self = disp->owner.data();
          if (!self || async->projectionGen.load(std::memory_order_acquire) != projGen) return;
          self->applyProjectedDirectory(std::move(entries), std::move(filtered), isReady, isIncremental,
                                        snapGen, snapCount, isCatalogue, std::move(lookup));
        });
  }).detach();
}

void FilesApp::applyProjectedDirectory(
    QVector<lerp::files::FileEntry> entries,
    std::vector<int> filtered,
    bool isReady,
    bool isIncremental,
    std::uint64_t snapGen,
    std::size_t snapCount,
    bool isCatalogue,
    std::unordered_map<QString, std::pair<std::size_t, std::uint64_t>> catalogueLookup) {
  m_snapTracker.record(snapGen, isReady, snapCount, isCatalogue);
  m_catalogueLookup = std::move(catalogueLookup);

  m_entries = std::move(entries);
  m_baseEntries = m_entries;
  rebuildPathIndex();
  commitFilteredIndices(std::move(filtered));

  if (!m_pendingSelectPath.isEmpty() && isReady) {
    const QString want = std::exchange(m_pendingSelectPath, {});
    selectByPath(want, true);
  }
  if (isReady && !isIncremental && !isVirtualDir(m_currentDir) && !isRemoteDir()) {
    const std::uint64_t fsGen = m_async->folderSizeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    startFolderSizeWorker(fsGen);
    if (m_viewMode == ViewMode::Columns) loadMillerParentAsync();
  }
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

void FilesApp::commitFilteredIndices(std::vector<int> filtered) {
  m_filtered = std::move(filtered);

  auto sortTxt = [this](const char* base, SortKey k) -> QString {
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

void FilesApp::applyFilterAndSort() {
  const std::uint64_t projGen = m_async->projectionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  const bool skipSort = (m_currentDir == recentVirtualPath());
  const SortKey sortKey = m_sortKey;

  if (m_entries.size() <= kAsyncSortThreshold) {
    commitFilteredIndices(computeFilteredSortedIndices(
        m_entries, m_filterQuery, sortKey, m_sortAsc, m_foldersFirst, skipSort));
    return;
  }

  // Offload large filter/sort passes to a worker thread so the UI never blocks.
  QVector<FileEntry> entriesCopy = m_entries;
  const QString queryCopy = m_filterQuery;
  const bool asc = m_sortAsc;
  const bool dirsFirst = m_foldersFirst;
  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, entriesCopy = std::move(entriesCopy), queryCopy, sortKey, asc, dirsFirst, skipSort, projGen]() {
    if (!disp->alive.load(std::memory_order_acquire) ||
        async->projectionGen.load(std::memory_order_acquire) != projGen) {
      return;
    }
    std::vector<int> filtered = computeFilteredSortedIndices(
        entriesCopy, queryCopy, sortKey, asc, dirsFirst, skipSort);
    if (async->projectionGen.load(std::memory_order_acquire) != projGen) return;
    UiDispatcher<FilesApp>::post(disp, [disp, async, filtered = std::move(filtered), projGen]() mutable {
      FilesApp* self = disp->owner.data();
      if (!self || async->projectionGen.load(std::memory_order_acquire) != projGen) return;
      self->commitFilteredIndices(std::move(filtered));
    });
  }).detach();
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
  if (isList && !isVirtualDir(m_currentDir) && !isRemoteDir()) {
    const std::uint64_t fsGen = m_async->folderSizeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    startFolderSizeWorker(fsGen);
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
  updateCataloguePolicy();
  applyFilterAndSort();
  if (m_sortKey == SortKey::Size && !isVirtualDir(m_currentDir) && !isRemoteDir()) {
    const std::uint64_t fsGen = m_async->folderSizeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    startFolderSizeWorker(fsGen);
  }
  savePreferences();
}

} // namespace lerp::files
