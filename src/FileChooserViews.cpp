// FileChooser views: header, sidebar/drives, breadcrumbs, list/grid rendering, preview pane, footer.
#include "FileChooserApp.hpp"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>
#include <set>
#include <thread>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

VolumeOpCallbacks FileChooserApp::makeVolumeCallbacks() {
  return makeVolumeOpCallbacks(m_disp, [](FileChooserApp* s) { return s->m_win; });
}

void FileChooserApp::buildHeaderInto(HeaderBar* hdr) {
  m_backBtn = makeIconButton(IconId::ChevL, [this]() { goBack(); });
  m_backBtn->setEnabled(false);
  hdr->left()->addChild(m_backBtn, 0.0);

  m_fwdBtn = makeIconButton(IconId::ChevR, [this]() { goForward(); });
  m_fwdBtn->setEnabled(false);
  hdr->left()->addChild(m_fwdBtn, 0.0);

  m_upBtn = makeIconButton(IconId::ArrowUp, [this]() { goUp(); });
  hdr->left()->addChild(m_upBtn, 0.0);

  auto* titleWidget = new WindowTitle();
  titleWidget->setTitle(m_spec.title);
  titleWidget->setAlign(FlexAlign::Start);
  hdr->left()->addChild(titleWidget, 1.0);

  auto* searchBtn = makeIconButton(IconId::Search, [this]() { toggleSearch(); });
  hdr->right()->addChild(searchBtn, 0.0);

  m_viewSeg = new Segmented();
  m_viewSeg->setOptions({QStringLiteral("List"), QStringLiteral("Grid")});
  m_viewSeg->setSelectedIndex(0);
  m_viewSeg->setControlHeight(Tokens::ControlSize::Sm);
  m_viewSeg->setOnChanged([this](int idx) { setViewMode(idx == 1 ? ViewMode::Grid : ViewMode::List); });
  hdr->right()->addChild(m_viewSeg, 0.0);

  auto* newFolderBtn = makeIconButton(IconId::FolderPlus, [this]() { showNewFolderDialog(); });
  hdr->right()->addChild(newFolderBtn, 0.0);

  m_sortBtn = makeIconButton(IconId::ArrowUpDown, [this]() { openSortMenu(); });
  hdr->right()->addChild(m_sortBtn, 0.0);

  auto* previewBtn = makeIconButton(IconId::PanelRight, [this]() { togglePreviewPane(); });
  hdr->right()->addChild(previewBtn, 0.0);
}

void FileChooserApp::buildBody() {
  // Full-Height Split: Frosted Left Sidebar (y=0) | Opaque Right Pane
  auto* split = new SplitView(FlexDirection::Row);
  m_win->contentRoot()->addChild(split, 1.0);

  // Left Sidebar (shared lerp::kit::Sidebar, full-height frosted glass from y=0)
  m_sidebar = new Sidebar();
  m_sidebar->setFrosted(true);
  m_sidebar->setSelectionStyle(SidebarSelectionStyle::Neutral);
  m_sidebar->setTitleHeader(m_win, QStringLiteral("Files"));
  rebuildSidebar();

  // Right Pane: HeaderBar + Path/Search + List/Grid + Footer
  auto* rightPane = new FlexItem(FlexDirection::Column);
  rightPane->setBackground(ColorRole::WindowBg, Tokens::Radius::None);

  auto* hdr = new HeaderBar();
  hdr->setHeightPx(Tokens::ControlSize::Header);
  hdr->attachToWindow(m_win, /*showWindowControls=*/true);
  buildHeaderInto(hdr);
  rightPane->addChild(hdr, 0.0);

  // Path / Breadcrumb + Collapsible Search Bar
  auto* navBar = new FlexItem(FlexDirection::Row);
  navBar->setBackgroundRole(ColorRole::SurfaceLow);
  navBar->setPadding(Tokens::Space::Xs + Tokens::Space::Xxs, Tokens::Space::Md);
  navBar->setSpacing(Tokens::Space::Sm);
  navBar->setAlign(FlexAlign::Center);
  navBar->setMinHeight(Tokens::ControlSize::HeroBtn);

  m_crumbBar = new BreadcrumbBar();
  m_crumbBar->setBackground(ColorRole::Transparent, Tokens::Radius::None);
  m_crumbBar->setPadding(Tokens::Space::None, Tokens::Space::None);
  m_crumbBar->setOnCrumbClicked([this](int, const QString& id) { navigateTo(id, true); });
  m_crumbBar->setOnDoubleClick([this]() { togglePathEdit(true); });
  navBar->addChild(m_crumbBar, 1.0);

  m_pathInput = new TextField();
  m_pathInput->setPlaceholder(QStringLiteral("Enter folder path (Tab to complete)..."));
  m_pathInput->setLeadingIcon(IconId::Folder);
  m_pathInput->setControlHeight(Tokens::ControlSize::Md);
  m_pathInput->setVisible(false);
  m_pathInput->setOnAccepted([this]() { commitPathInput(); });
  m_pathInput->setOnKeyPressed([this](int key, Qt::KeyboardModifiers mods) -> bool {
    if (key == Qt::Key_Escape) {
      togglePathEdit(false);
      return true;
    }
    if (key == Qt::Key_Tab && mods == Qt::NoModifier) {
      completePathInput();
      return true;
    }
    return false;
  });
  navBar->addChild(m_pathInput, 1.0);

  auto* editPathBtn = makeIconButton(IconId::Sliders, [this]() { togglePathEdit(true); },
                                     Tokens::ControlSize::Sm, 13.0);
  navBar->addChild(editPathBtn, 0.0);

  m_searchField = new SearchField();
  m_searchField->setPlaceholder(QStringLiteral("Filter in folder..."));
  m_searchField->setShowZeroMatches(true);
  m_searchField->setFixedWidth(224.0);
  m_searchField->setVisible(false);
  m_searchField->setOnTextChanged([this](const QString& q) {
    m_searchQuery = q.trimmed();
    applyFilterAndSort();
    if (!m_searchQuery.isEmpty() && !m_filtered.empty()) {
      setSingleSelection(0, true, /*manual=*/false);
    }
  });
  m_searchField->setOnAccepted([this]() {
    if (!m_filtered.empty()) {
      const int idx = (m_cursorIdx >= 0 && m_cursorIdx < static_cast<int>(m_filtered.size())) ? m_cursorIdx : 0;
      m_searchField->clearFocus();
      onItemDoubleClicked(idx);
    }
  });
  m_searchField->setOnKeyPressed([this](int key, Qt::KeyboardModifiers) -> bool {
    if (key == Qt::Key_Escape) {
      closeSearchPreservingSelection();
      return true;
    }
    if (key == Qt::Key_Down && !m_filtered.empty()) {
      m_searchField->clearFocus();
      const int idx = (m_cursorIdx >= 0 && m_cursorIdx < static_cast<int>(m_filtered.size())) ? m_cursorIdx : 0;
      setSingleSelection(idx, true, /*manual=*/false);
      return true;
    }
    return false;
  });
  navBar->addChild(m_searchField, 0.0);

  rightPane->addChild(navBar, 0.0);
  rightPane->addChild(new Divider(false), 0.0);

  // Right Content Area (List/Grid + Preview)
  auto* centerRow = new FlexItem(FlexDirection::Row);
  centerRow->setBackgroundRole(ColorRole::WindowBg);
  rightPane->addChild(centerRow, 1.0);

  auto* listWrap = new FlexItem(FlexDirection::Column);
  listWrap->setBackgroundRole(ColorRole::WindowBg);

  // Clickable Sortable List Header Row
  m_listHeader = new FlexItem(FlexDirection::Row);
  m_listHeader->setBackgroundRole(ColorRole::SurfaceLow);
  m_listHeader->setPadding(Tokens::Space::Xs + Tokens::Space::Xxs, Tokens::Space::Md + Tokens::Space::Xxs);
  m_listHeader->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);
  m_listHeader->setAlign(FlexAlign::Center);
  auto makeColHdr = [this](const QString& text, SortKey key, qreal fixedW, TextAlign align, Label*& outLbl) {
    auto* cell = new FlexItem(FlexDirection::Row);
    cell->setPadding(Tokens::Space::Xxs, Tokens::Space::Xs);
    cell->setRadius(Tokens::Radius::Sm);
    cell->setHoverRole(ColorRole::SurfaceHigh);
    cell->setAlign(FlexAlign::Center);
    if (fixedW > 0.0) cell->setFixedWidth(fixedW);
    auto* l = new Label();
    l->setText(text);
    l->setFontSize(Tokens::Type::Caption);
    l->setFontWeight(QFont::DemiBold);
    l->setColorRole(ColorRole::TextMuted);
    l->setTextAlign(align);
    cell->addChild(l, 1.0);
    cell->setOnClick([this, key]() {
      if (m_sortKey == key) m_sortAsc = !m_sortAsc;
      else { m_sortKey = key; m_sortAsc = (key == SortKey::Name || key == SortKey::Type); }
      applyFilterAndSort();
    });
    outLbl = l;
    return cell;
  };
  m_listHeader->addChild(makeColHdr(QStringLiteral("↑ Name"), SortKey::Name, 0.0, TextAlign::Start, m_hdrNameLbl), 1.0);
  m_listHeader->addChild(makeColHdr(QStringLiteral("Type"), SortKey::Type, kTypeColW, TextAlign::Start, m_hdrTypeLbl), 0.0);
  m_listHeader->addChild(makeColHdr(QStringLiteral("Size"), SortKey::Size, kSizeColW, TextAlign::End, m_hdrSizeLbl), 0.0);
  m_listHeader->addChild(makeColHdr(QStringLiteral("Modified"), SortKey::Modified, kModColW, TextAlign::End, m_hdrModLbl), 0.0);
  listWrap->addChild(m_listHeader, 0.0);

  m_listHdrSep = new Divider(false);
  listWrap->addChild(m_listHdrSep, 0.0);

  // Native StatusPage Empty / Filtered State
  m_emptyState = new StatusPage();
  m_emptyState->setCompact(true);
  m_emptyState->setIcon(IconId::Folder, ColorRole::TextMuted);
  m_emptyState->setTitle(QStringLiteral("This Folder is Empty"));
  m_emptyState->setVisible(false);
  listWrap->addChild(m_emptyState, 1.0);

  // Recycled List View
  m_listView = new VirtualList();
  m_listView->setRowHeight(Tokens::ControlSize::RowDefault);
  m_listView->setSpacing(Tokens::Space::Xxs);
  m_listView->setRowFactory([this](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    auto row = std::make_unique<ListRow>();
    row->app = this;
    row->root = new FlexItem(FlexDirection::Row, parent);
    row->root->setPadding(Tokens::Space::None, Tokens::Space::Md + Tokens::Space::Xxs);
    row->root->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);
    row->root->setAlign(FlexAlign::Center);
    row->root->setRadius(Tokens::Radius::Md);
    row->root->setHoverRole(ColorRole::Surface);

    row->iconView = new ImageView();
    row->iconView->setFixedSize(Tokens::Space::Xl, Tokens::Space::Xl);
    row->iconView->setFit(ImageFit::Contain);
    row->root->addChild(row->iconView, 0.0);

    row->nameLbl = new Label();
    row->nameLbl->setFontSize(Tokens::Type::BodySm);
    row->nameLbl->setColorRole(ColorRole::Text);
    row->nameLbl->setElide(TextElide::Right);
    row->root->addChild(row->nameLbl, 1.0);

    row->typeLbl = new Label();
    row->typeLbl->setFontSize(Tokens::Type::Label);
    row->typeLbl->setColorRole(ColorRole::TextMuted);
    row->typeLbl->setElide(TextElide::Right);
    row->typeLbl->setFixedWidth(kTypeColW);
    row->root->addChild(row->typeLbl, 0.0);

    row->sizeLbl = new Label();
    row->sizeLbl->setFontSize(Tokens::Type::Label);
    row->sizeLbl->setColorRole(ColorRole::TextMuted);
    row->sizeLbl->setTextAlign(TextAlign::End);
    row->sizeLbl->setFixedWidth(kSizeColW);
    row->root->addChild(row->sizeLbl, 0.0);

    row->modLbl = new Label();
    row->modLbl->setFontSize(Tokens::Type::Label);
    row->modLbl->setColorRole(ColorRole::TextMuted);
    row->modLbl->setTextAlign(TextAlign::End);
    row->modLbl->setFixedWidth(kModColW);
    row->root->addChild(row->modLbl, 0.0);

    ListRow* raw = row.get();
    row->root->setOnClickEx([this, raw](Qt::KeyboardModifiers mods, Qt::MouseButton) {
      onItemClicked(raw->idx, mods);
    });
    row->root->setOnDoubleClick([this, raw]() { onItemDoubleClicked(raw->idx); });
    return row;
  });
  listWrap->addChild(m_listView, 1.0);

  // Recycled Grid View (3-line wrapped labels + dynamic column spacing)
  m_gridView = new VirtualGrid();
  const auto initGrid = gridMetricsForZoom(m_zoom);
  m_gridView->setCellSize(initGrid.cellW, initGrid.cellH);
  m_gridView->setSpacing(Tokens::Space::Sm);
  m_gridView->setPadding(Tokens::Space::Md);
  m_gridView->setVisible(false);
  m_gridView->setCellFactory([this, initGrid](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    auto cell = std::make_unique<GridCell>();
    cell->app = this;
    cell->root = new FlexItem(FlexDirection::Column, parent);
    cell->root->setClip(true);
    cell->root->setPadding(Tokens::Space::Sm, Tokens::Space::Xs);
    cell->root->setSpacing(Tokens::Space::Xs);
    cell->root->setAlign(FlexAlign::Center);
    cell->root->setJustify(FlexJustify::Start);
    cell->root->setRadius(Tokens::Radius::Lg);
    cell->root->setHoverRole(ColorRole::Surface);

    cell->thumb = new ImageView();
    cell->thumb->setFixedSize(initGrid.iconDim, initGrid.iconDim);
    cell->thumb->setFit(ImageFit::Contain);
    cell->thumb->setRadius(Tokens::Radius::Sm);
    cell->root->addChild(cell->thumb, 0.0);

    cell->nameLbl = new Label();
    cell->nameLbl->setFontSize(Tokens::Type::Label);
    cell->nameLbl->setColorRole(ColorRole::Text);
    cell->nameLbl->setTextAlign(TextAlign::Center);
    cell->nameLbl->setWrap(true);
    cell->nameLbl->setMaxLines(3);
    cell->nameLbl->setElide(TextElide::None);
    cell->nameLbl->setFixedWidth(initGrid.textW);
    cell->root->addChild(cell->nameLbl, 0.0);

    GridCell* raw = cell.get();
    cell->root->setOnClickEx([this, raw](Qt::KeyboardModifiers mods, Qt::MouseButton) {
      onItemClicked(raw->idx, mods);
    });
    cell->root->setOnDoubleClick([this, raw]() { onItemDoubleClicked(raw->idx); });
    return cell;
  });
  listWrap->addChild(m_gridView, 1.0);

  centerRow->addChild(listWrap, 1.0);

  // Collapsible Right Preview Pane (F8)
  m_previewSep = new Divider(true);
  m_previewSep->setVisible(false);
  centerRow->addChild(m_previewSep, 0.0);

  m_previewPane = new FlexItem(FlexDirection::Column);
  m_previewPane->setBackgroundRole(ColorRole::SurfaceLow);
  m_previewPane->setFixedWidth(kPreviewPaneW);
  m_previewPane->setPadding(Tokens::Space::Lg, Tokens::Space::Md + Tokens::Space::Xxs);
  m_previewPane->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);
  m_previewPane->setAlign(FlexAlign::Center);
  m_previewPane->setVisible(false);

  m_previewImg = new ImageView();
  m_previewImg->setFixedSize(kPreviewInnerW, 140.0);
  m_previewImg->setFit(ImageFit::Contain);
  m_previewImg->setRadius(Tokens::Radius::Md);
  m_previewPane->addChild(m_previewImg, 0.0);

  m_previewName = new Label();
  m_previewName->setFontSize(Tokens::Type::BodySm);
  m_previewName->setFontWeight(QFont::DemiBold);
  m_previewName->setColorRole(ColorRole::Text);
  m_previewName->setTextAlign(TextAlign::Center);
  m_previewName->setElide(TextElide::Right);
  m_previewName->setFixedWidth(kPreviewInnerW);
  m_previewPane->addChild(m_previewName, 0.0);

  m_previewMeta = new Label();
  m_previewMeta->setFontSize(Tokens::Type::Caption);
  m_previewMeta->setColorRole(ColorRole::TextMuted);
  m_previewMeta->setElide(TextElide::Right);
  m_previewMeta->setFixedWidth(kPreviewInnerW);
  m_previewPane->addChild(m_previewMeta, 0.0);

  m_previewText = new Label();
  m_previewText->setFontSize(Tokens::Type::Caption);
  m_previewText->setMonospace(true);
  m_previewText->setColorRole(ColorRole::TextMuted);
  m_previewText->setWrap(true);
  m_previewText->setMaxLines(12);
  m_previewText->setFixedWidth(kPreviewInnerW);
  m_previewPane->addChild(m_previewText, 1.0);

  centerRow->addChild(m_previewPane, 0.0);

  buildFooterInto(rightPane);
  split->setFirstPane(m_sidebar, 214.0, 175.0, 300.0);
  split->setSecondPane(rightPane);
}

void FileChooserApp::buildFooterInto(FlexItem* parentPane) {
  parentPane->addChild(new Divider(false), 0.0);

  auto* footWrap = new FlexItem(FlexDirection::Column);
  footWrap->setBackgroundRole(ColorRole::SurfaceLow);
  footWrap->setPadding(Tokens::Space::Sm + Tokens::Space::Xxs, Tokens::Space::Md + Tokens::Space::Xxs);
  footWrap->setSpacing(Tokens::Space::Sm);

  // Save-mode filename row
  if (m_spec.mode == QLatin1String("save")) {
    auto* nameRow = new FlexItem(FlexDirection::Row);
    nameRow->setAlign(FlexAlign::Center);
    nameRow->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);

    auto* lbl = new Label();
    lbl->setText(QStringLiteral("Name:"));
    lbl->setFontSize(Tokens::Type::BodySm);
    lbl->setFontWeight(QFont::Medium);
    lbl->setColorRole(ColorRole::Text);
    nameRow->addChild(lbl, 0.0);

    m_saveNameField = new TextField();
    m_saveNameField->setPlaceholder(QStringLiteral("Enter file name..."));
    m_saveNameField->setText(m_spec.currentName);
    m_saveNameField->setControlHeight(Tokens::ControlSize::Md);
    m_saveNameField->setOnTextChanged([this](const QString&) { syncAcceptState(); });
    m_saveNameField->setOnAccepted([this]() { acceptSelection(); });
    m_saveNameField->setOnKeyPressed([this](int key, Qt::KeyboardModifiers) -> bool {
      // Escape inside Save filename field returns focus to file list.
      if (key == Qt::Key_Escape) {
        m_saveNameField->clearFocus();
        return true;
      }
      return false;
    });
    nameRow->addChild(m_saveNameField, 1.0);

    m_restoreNameBtn = makeIconButton(IconId::Reset, [this]() {
      if (m_saveNameField) {
        m_saveNameField->setText(m_spec.currentName);
        focusSaveFilenameStem();
      }
    }, Tokens::ControlSize::Md, 14.0, ButtonVariant::Subtle);
    m_restoreNameBtn->setVisibleInLayout(false);
    nameRow->addChild(m_restoreNameBtn, 0.0);

    footWrap->addChild(nameRow, 0.0);
  }

  // Bottom Action Bar: [Filter Combo] [Choices Button] [Status] ... [Cancel] [Accept]
  auto* actRow = new FlexItem(FlexDirection::Row);
  actRow->setAlign(FlexAlign::Center);
  actRow->setSpacing(Tokens::Space::Sm);

  if (!m_spec.filters.empty()) {
    std::vector<QString> opts;
    opts.reserve(m_spec.filters.size() + 1);
    for (const auto& f : m_spec.filters) opts.push_back(f.name);
    opts.push_back(QStringLiteral("All Files"));

    m_filterCombo = new ComboBox();
    m_filterCombo->setOptions(opts);
    m_filterCombo->setSelectedIndex(std::clamp(m_activeFilterIdx, 0, static_cast<int>(m_spec.filters.size()) - 1));
    m_filterCombo->setControlHeight(Tokens::ControlSize::Md);
    m_filterCombo->setOnChanged([this](int idx) {
      if (idx >= static_cast<int>(m_spec.filters.size())) {
        m_showAllOverride = true;
      } else {
        m_showAllOverride = false;
        m_activeFilterIdx = idx;
      }
      applyFilterAndSort();
    });
    actRow->addChild(m_filterCombo, 0.0);
  }

  if (!m_spec.choices.empty()) {
    auto* chBtn = new Button();
    chBtn->setText(QStringLiteral("Options"));
    chBtn->setIcon(IconId::Sliders);
    chBtn->setIconSize(14.0);
    chBtn->setVariant(ButtonVariant::Utility);
    chBtn->setRadius(Tokens::Radius::Md);
    chBtn->setControlHeight(Tokens::ControlSize::Md);
    chBtn->setFixedWidth(98.0);
    chBtn->setOnClick([this, chBtn]() { openChoicesPopover(chBtn); });
    actRow->addChild(chBtn, 0.0);
  }

  auto* statusPad = new FlexItem(FlexDirection::Row);
  statusPad->setPadding(Tokens::Space::None, Tokens::Space::Xs + Tokens::Space::Xxs);
  m_statusLbl = new Label();
  m_statusLbl->setFontSize(Tokens::Type::Label);
  m_statusLbl->setColorRole(ColorRole::TextMuted);
  m_statusLbl->setElide(TextElide::Right);
  statusPad->addChild(m_statusLbl, 1.0);
  actRow->addChild(statusPad, 1.0);

  auto* cancelBtn = new Button();
  cancelBtn->setText(QStringLiteral("Cancel"));
  cancelBtn->setVariant(ButtonVariant::Utility);
  cancelBtn->setRadius(Tokens::Radius::Md);
  cancelBtn->setControlHeight(Tokens::ControlSize::Md);
  cancelBtn->setFixedWidth(84.0);
  cancelBtn->setOnClick([this]() { m_win->close(); });
  actRow->addChild(cancelBtn, 0.0);

  m_acceptBtn = new Button();
  m_acceptBtn->setText(m_spec.acceptLabel);
  m_acceptBtn->setVariant(ButtonVariant::Primary);
  m_acceptBtn->setRadius(Tokens::Radius::Md);
  m_acceptBtn->setControlHeight(Tokens::ControlSize::Md);
  m_acceptBtn->setFixedWidth(96.0);
  m_acceptBtn->setOnClick([this]() { acceptSelection(); });
  actRow->addChild(m_acceptBtn, 0.0);

  footWrap->addChild(actRow, 0.0);
  parentPane->addChild(footWrap, 0.0);
}

void FileChooserApp::setZoom(double z) {
  m_zoom = std::clamp(z, 0.70, 1.70);
  m_listView->setRowHeight(std::lround(Tokens::ControlSize::RowDefault * m_zoom));
  const auto gm = gridMetricsForZoom(m_zoom);
  m_gridView->setCellSize(gm.cellW, gm.cellH);
  refreshViews();
}

void FileChooserApp::scrollCursorIntoView(int idx) {
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return;
  if (m_viewMode == ViewMode::List) m_listView->scrollToIndex(idx);
  else m_gridView->scrollToIndex(idx);
}

void FileChooserApp::rebuildSidebar() {
  if (!m_sidebar) return;
  m_sidebar->clear();

  auto addPlace = [this](const QString& label, const QString& path, IconId ic) {
    const QString clean = QDir::cleanPath(path);
    Sidebar::ItemSpec spec(clean, label, ic);
    spec.onClick = [this, path]() { navigateTo(path, true); };
    m_sidebar->addItem(spec);
  };

  const QString home = QDir::cleanPath(QDir::homePath());
  addPlace(QStringLiteral("Home"), home, IconId::Home);
  struct PlaceDef { const char* name; QStandardPaths::StandardLocation loc; const char* sub; IconId ic; };
  static constexpr PlaceDef kPlaces[] = {
      {"Documents", QStandardPaths::DocumentsLocation, "/Documents", IconId::FileText},
      {"Downloads", QStandardPaths::DownloadLocation, "/Downloads", IconId::Download},
      {"Music", QStandardPaths::MusicLocation, "/Music", IconId::Music},
      {"Pictures", QStandardPaths::PicturesLocation, "/Pictures", IconId::Wallpaper},
      {"Videos", QStandardPaths::MoviesLocation, "/Videos", IconId::Video},
  };
  std::set<QString> seen;
  for (const auto& p : kPlaces) {
    QString full = QStandardPaths::writableLocation(p.loc);
    if (full.isEmpty()) full = home + QString::fromLatin1(p.sub);
    full = QDir::cleanPath(full);
    if (full == home || !QFileInfo(full).isDir() || !seen.insert(full).second) continue;
    addPlace(QString::fromLatin1(p.name), full, p.ic);
  }

  if (!m_drives.empty()) {
    m_sidebar->addSection(QStringLiteral("Locations"));
    for (const auto& d : m_drives) {
      const QString mp = QString::fromStdString(d.mountPath);
      const QString nameQ = QString::fromStdString(d.name);
      const std::string volId = d.id;
      const bool canSafelyRemove = (mp != QLatin1String("/")) && (d.canUnmount || d.canEject || d.canStop);
      const QString itemId = (d.mounted && !mp.isEmpty())
          ? QDir::cleanPath(mp)
          : QStringLiteral("__unmounted:") + QString::fromStdString(volId);
      Sidebar::ItemSpec spec(itemId, nameQ, d.removable ? IconId::HardDrive : IconId::Database,
                             d.mounted ? QString{} : QStringLiteral("Unmounted"));
      spec.onClick = [this, mp, volId, nameQ, mounted = d.mounted]() {
        if (mounted && !mp.isEmpty()) navigateTo(mp, true);
        else mountAndOpenDrive(volId, nameQ);
      };
      if (d.mounted && canSafelyRemove) {
        const bool preferEject = (d.canEject || d.canStop);
        spec.trailing = makeIconButton(IconId::Eject, [this, volId, nameQ, mp, preferEject]() {
          if (preferEject) ejectDrive(volId, nameQ, mp);
          else unmountDrive(volId, nameQ, mp);
        }, Tokens::ControlSize::Xs, 12.0, ButtonVariant::Ghost);
      }
      m_sidebar->addItem(spec);
    }
  }
  m_sidebar->setSelectedId(QDir::cleanPath(m_currentDir), false);
  m_sidebar->syncContentGeometry();
}

void FileChooserApp::refreshDrivesAsync() {
  auto drives = listSystemDrivesMainThread();
  auto disp = m_disp;
  std::thread([disp, drives = std::move(drives)]() mutable {
    fillDriveCapacities(drives);
    UiDispatcher<FileChooserApp>::post(disp, [disp, drives = std::move(drives)]() mutable {
      FileChooserApp* self = disp->owner.data();
      if (!self) return;
      self->m_drives = std::move(drives);
      if (!self->m_currentDir.isEmpty() && !QFileInfo(self->m_currentDir).isDir()) {
        self->navigateTo(QDir::homePath(), false);
      } else {
        self->rebuildSidebar();
        if (!self->m_currentDir.isEmpty()) self->rebuildBreadcrumbs();
      }
    });
  }).detach();
}

void FileChooserApp::mountAndOpenDrive(const std::string& volId, const QString& name) {
  m_win->showToast(QStringLiteral("Mounting \"%1\"…").arg(name), ToastTone::Neutral, 1800);
  auto disp = m_disp;
  mountSystemDriveAsync(volId, [disp, name](bool ok, std::string out) {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FileChooserApp* self = disp->owner.data();
    self->refreshDrivesAsync();
    if (ok && !out.empty()) {
      self->navigateTo(QString::fromStdString(out), true);
    } else if (!out.empty()) {
      self->m_win->showToast(QStringLiteral("Mount failed: %1").arg(QString::fromStdString(out)),
                             ToastTone::Danger, 3400);
    }
  }, makeVolumeCallbacks());
}

void FileChooserApp::unmountDrive(const std::string& volId, const QString& name, const QString& mountPath) {
  if (!mountPath.isEmpty() && (m_currentDir == mountPath || m_currentDir.startsWith(mountPath + QLatin1Char('/')))) {
    navigateTo(QDir::homePath(), false);
  }
  auto disp = m_disp;
  unmountSystemDriveAsync(volId, [disp, name](bool ok, std::string err) {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FileChooserApp* self = disp->owner.data();
    self->refreshDrivesAsync();
    if (ok) {
      self->m_win->showToast(QStringLiteral("Unmounted \"%1\"").arg(name), ToastTone::Success, 2400);
    } else if (!err.empty()) {
      self->m_win->showToast(QStringLiteral("Cannot unmount: %1").arg(QString::fromStdString(err)),
                             ToastTone::Danger, 3600);
    }
  }, makeVolumeCallbacks());
}

void FileChooserApp::ejectDrive(const std::string& volId, const QString& name, const QString& mountPath) {
  if (!mountPath.isEmpty() && (m_currentDir == mountPath || m_currentDir.startsWith(mountPath + QLatin1Char('/')))) {
    navigateTo(QDir::homePath(), false);
  }
  auto disp = m_disp;
  ejectSystemDriveAsync(volId, [disp, name](bool ok, std::string err) {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FileChooserApp* self = disp->owner.data();
    self->refreshDrivesAsync();
    if (ok) {
      self->m_win->showToast(QStringLiteral("\"%1\" can now be safely unplugged").arg(name), ToastTone::Success, 3000);
    } else if (!err.empty()) {
      self->m_win->showToast(QStringLiteral("Cannot eject: %1").arg(QString::fromStdString(err)),
                             ToastTone::Danger, 3600);
    }
  }, makeVolumeCallbacks());
}

void FileChooserApp::rebuildBreadcrumbs() {
  const auto pathCrumbs = buildPathBreadcrumbs(m_currentDir, m_drives);
  const std::size_t start = pathCrumbs.size() > 5 ? (pathCrumbs.size() - 5) : 0;
  std::vector<BreadcrumbBar::Crumb> crumbs;
  crumbs.reserve(pathCrumbs.size() - start);
  for (std::size_t i = start; i < pathCrumbs.size(); ++i) {
    crumbs.emplace_back(pathCrumbs[i].path, pathCrumbs[i].label, pathCrumbs[i].icon);
  }
  m_crumbBar->setCrumbs(crumbs);
  m_win->relayoutIfDirty(false);
}

void FileChooserApp::togglePathEdit(bool edit, const QString& overrideText, bool selectAll) {
  m_pathEditMode = edit;
  m_crumbBar->setVisible(!edit);
  m_pathInput->setVisible(edit);
  if (edit) {
    const QString init = overrideText.isEmpty() ? m_currentDir : overrideText;
    m_pathInput->setText(init);
    Motion::fadeIn(m_pathInput, 135, 0.985);
    m_pathInput->focusInput();
    if (selectAll) m_pathInput->selectAll();
    else m_pathInput->setCursorPosition(static_cast<int>(init.size()));
  } else {
    m_pathInput->clearFocus();
    Motion::fadeIn(m_crumbBar, 130, 0.99);
  }
  m_win->relayoutIfDirty(false);
}

void FileChooserApp::commitPathInput() {
  QString target = m_pathInput->text().trimmed();
  if (target.startsWith(QLatin1Char('~'))) {
    target = QDir::homePath() + target.mid(1);
  } else if (!target.startsWith(QLatin1Char('/'))) {
    target = QDir(m_currentDir).filePath(target);
  }
  const QFileInfo fi(target);
  if (fi.exists() && fi.isDir()) {
    togglePathEdit(false);
    navigateTo(fi.canonicalFilePath().isEmpty() ? fi.absoluteFilePath() : fi.canonicalFilePath(), true);
  } else if (fi.exists() && fi.isFile() && !m_spec.directory) {
    togglePathEdit(false);
    navigateTo(fi.absolutePath(), true);
    if (m_saveNameField) m_saveNameField->setText(fi.fileName());
  }
}

void FileChooserApp::completePathInput() {
  if (const auto completed = completePathText(m_pathInput->text())) {
    m_pathInput->setText(*completed);
    m_pathInput->setCursorPosition(static_cast<int>(completed->size()));
  }
}

void FileChooserApp::toggleSearch(bool forceOpen) {
  m_searchOpen = forceOpen ? true : !m_searchOpen;
  m_searchField->setVisible(m_searchOpen);
  if (m_searchOpen) {
    Motion::fadeIn(m_searchField, 135, 0.985);
    m_searchField->focusInput();
  } else {
    m_searchField->clear();
    m_searchQuery.clear();
    m_searchField->setMatchCount(0, 0);
    applyFilterAndSort();
  }
  m_win->relayoutIfDirty(false);
}

void FileChooserApp::setViewMode(ViewMode mode) {
  if (m_viewMode == mode) return;
  m_viewMode = mode;
  const bool isGrid = (mode == ViewMode::Grid);
  m_listHeader->setVisible(!isGrid);
  m_listHdrSep->setVisible(!isGrid);
  updateViewportVisibility();
  refreshViews();
  m_win->relayoutIfDirty(true);
  Motion::fadeIn(isGrid ? static_cast<QQuickItem*>(m_gridView) : static_cast<QQuickItem*>(m_listView), 140, 0.994);
}

void FileChooserApp::togglePreviewPane() {
  m_previewOpen = !m_previewOpen;
  if (m_previewOpen) updatePreview();
  Motion::revealWidth(m_previewPane, m_previewOpen, kPreviewPaneW, m_previewSep, 200);
}

void FileChooserApp::openSortMenu() {
  std::vector<MenuItem> items;
  auto addSort = [&](const QString& label, SortKey key) {
    MenuItem m;
    m.label = label;
    m.checked = (m_sortKey == key);
    m.onTriggered = [this, key]() {
      if (m_sortKey == key) m_sortAsc = !m_sortAsc;
      else { m_sortKey = key; m_sortAsc = (key == SortKey::Name || key == SortKey::Type); }
      applyFilterAndSort();
    };
    items.push_back(std::move(m));
  };
  addSort(QStringLiteral("A–Z"), SortKey::Name);
  addSort(QStringLiteral("Last Modified"), SortKey::Modified);
  addSort(QStringLiteral("Size"), SortKey::Size);
  addSort(QStringLiteral("Type"), SortKey::Type);
  items.push_back(MenuItem::makeSeparator());
  {
    MenuItem m;
    m.label = QStringLiteral("Folders Before Files");
    m.checked = m_foldersFirst;
    m.onTriggered = [this]() {
      m_foldersFirst = !m_foldersFirst;
      applyFilterAndSort();
    };
    items.push_back(std::move(m));
  }
  {
    MenuItem m;
    m.label = QStringLiteral("Show Hidden Files");
    m.shortcut = QStringLiteral("Ctrl+H");
    m.checked = m_showHidden;
    m.onTriggered = [this]() {
      m_showHidden = !m_showHidden;
      reloadCurrentDir();
    };
    items.push_back(std::move(m));
  }
  const QPointF anchor = m_sortBtn->mapToScene(QPointF(0.0, m_sortBtn->height() + Tokens::Space::Xs + Tokens::Space::Xxs));
  showContextMenu(m_win, anchor, items, 200.0);
}

void FileChooserApp::updateViewportVisibility() {
  const bool empty = m_filtered.empty();
  const bool isGrid = (m_viewMode == ViewMode::Grid);
  m_emptyState->setVisible(empty);
  m_listView->setVisible(!empty && !isGrid);
  m_gridView->setVisible(!empty && isGrid);
  if (empty) {
    const bool hiddenByFilter = !m_allEntries.empty();
    m_emptyState->setIcon(hiddenByFilter ? IconId::Search : IconId::Folder, ColorRole::TextMuted);
    m_emptyState->setTitle(hiddenByFilter ? QStringLiteral("No Matching Files")
                                          : QStringLiteral("This Folder is Empty"));
    m_emptyState->setDescription(hiddenByFilter
                                     ? QStringLiteral("No files match the current search or file type filter.")
                                     : QStringLiteral("Items in this folder will appear here."));
    if (hiddenByFilter) {
      m_emptyState->setPrimaryAction(QStringLiteral("Show All Files"), [this]() {
        m_searchQuery.clear();
        m_searchField->clear();
        m_showAllOverride = true;
        if (m_filterCombo && !m_spec.filters.empty()) {
          m_filterCombo->setSelectedIndex(static_cast<int>(m_spec.filters.size()));
        }
        applyFilterAndSort();
      });
    } else {
      m_emptyState->setPrimaryAction(QString(), nullptr);
    }
  }
  m_win->relayoutIfDirty(false);
}

void FileChooserApp::refreshViews() {
  if (m_viewMode == ViewMode::Grid) m_gridView->refreshVisible();
  else m_listView->refreshVisible();
}

void FileChooserApp::requestThumbAsync(const QString& path, int dim, bool priority, qint64 modifiedMs) {
  m_thumbScheduler.request(path, dim, priority, modifiedMs);
}

void FileChooserApp::bindListRow(ListRow* row, int index) {
  if (index < 0 || index >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_filtered[static_cast<std::size_t>(index)];
  const bool sel = m_selected.count(e.path.toStdString()) > 0;
  row->root->setBackgroundRole(sel ? ColorRole::SurfaceHigh : ColorRole::Transparent);
  row->root->setHoverRole(sel ? ColorRole::SurfaceHigh : ColorRole::Surface);
  row->nameLbl->setText(e.name);
  row->typeLbl->setText(e.typeText.isEmpty()
                            ? (e.isDir ? QStringLiteral("Folder") : QStringLiteral("File"))
                            : e.typeText);
  row->sizeLbl->setText(e.isDir ? QStringLiteral("—") : (e.sizeText.isEmpty() ? formatFileSize(e.sizeBytes) : e.sizeText));
  row->modLbl->setText(formatFileTimestamp(e.modifiedMs));

  QImage img;
  if (!e.isDir && isThumbnailableFilename(e.name) && ThumbnailPool::instance().tryGet(e.path, 48, img) && !img.isNull()) {
    row->iconView->setImage(img);
  } else {
    row->iconView->setImage(IconThemeCache::instance().iconFor(e.isDir, e.path, e.iconName, {}, 32));
    if (!e.isDir && isThumbnailableFilename(e.name)) requestThumbAsync(e.path, 128, false, e.modifiedMs);
  }
}

void FileChooserApp::bindGridCell(GridCell* cell, int index) {
  if (index < 0 || index >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_filtered[static_cast<std::size_t>(index)];
  const bool sel = m_selected.count(e.path.toStdString()) > 0;
  const auto gm = gridMetricsForZoom(m_zoom);
  const qreal icDim = gm.iconDim;
  const qreal textW = gm.textW;
  const int fontPx = static_cast<int>(std::lround(static_cast<double>(Tokens::Type::Label) * std::clamp(m_zoom, 0.90, 1.20)));

  cell->root->setBackgroundRole(sel ? ColorRole::SurfaceHigh : ColorRole::Transparent);
  cell->root->setHoverRole(sel ? ColorRole::SurfaceHigh : ColorRole::Surface);
  cell->thumb->setFixedSize(icDim, icDim);
  cell->nameLbl->setFontSize(fontPx);
  cell->nameLbl->setFixedWidth(textW);
  cell->nameLbl->setText(formatWrappedFilename(e.name, fontPx, textW, 3, QFont::Normal));

  if (!e.isDir && isThumbnailableFilename(e.name)) {
    QImage img;
    if (ThumbnailPool::instance().tryGet(e.path, 128, img) && !img.isNull()) {
      cell->thumb->setImage(img);
    } else {
      cell->thumb->setImage(IconThemeCache::instance().iconFor(false, e.path, e.iconName, {}, 64));
      requestThumbAsync(e.path, 256, false, e.modifiedMs);
    }
  } else {
    cell->thumb->setImage(IconThemeCache::instance().iconFor(e.isDir, e.path, e.iconName, {}, 64));
  }
}

void FileChooserApp::updatePreview() {
  if (!m_previewOpen) return;
  if (m_selected.empty()) {
    m_previewImg->clear();
    m_previewName->setText(QStringLiteral("No Selection"));
    m_previewMeta->setText(QStringLiteral("Select a file to preview"));
    m_previewText->setText(QString());
    return;
  }
  const QString path = QString::fromStdString(*m_selected.begin());
  const QFileInfo fi(path);
  m_previewName->setText(fi.fileName());
  m_previewMeta->setText(QStringLiteral("%1 · %2")
                             .arg(fi.isDir() ? QStringLiteral("Folder") : formatFileSize(fi.size()),
                                  formatFileTimestamp(fi.lastModified().toMSecsSinceEpoch())));
  m_previewText->setText(QString());
  if (!fi.isDir() && isThumbnailableFilename(fi.fileName())) {
    QImage img;
    if (ThumbnailPool::instance().tryGet(path, 220, img) && !img.isNull()) {
      m_previewImg->setImage(img);
    } else {
      m_previewImg->setImage(IconThemeCache::instance().iconFor(false, path, {}, {}, 64));
      requestThumbAsync(path, 320, /*priority=*/true);
    }
  } else {
    m_previewImg->setImage(IconThemeCache::instance().iconFor(fi.isDir(), path, {}, {}, 64));
    if (!fi.isDir() && fi.size() > 0 && fi.size() < 512 * 1024) {
      const std::uint64_t pgen = m_previewGen.fetch_add(1, std::memory_order_acq_rel) + 1;
      auto disp = m_disp;
      std::thread([disp, path, pgen]() {
        QString snippet = lerp::files::readTextPreviewSync(path, 600).trimmed();
        if (snippet.isEmpty()) return;
        UiDispatcher<FileChooserApp>::post(disp, [disp, snippet = std::move(snippet), pgen]() {
          FileChooserApp* self = disp->owner.data();
          if (!self || self->m_previewGen.load(std::memory_order_acquire) != pgen) return;
          if (self->m_previewText) self->m_previewText->setText(snippet);
        });
      }).detach();
    }
  }
}

} // namespace lerp::files
