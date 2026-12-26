// FileChooser views: header, sidebar/drives, breadcrumbs, list/grid rendering, preview pane, footer.
#include "FileChooserApp.hpp"
#include "lerp/kit/UI.hpp"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>
#include <set>
#include <thread>
#include <utility>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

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

  hdr->left()->addChild(
      ui::WindowTitle(m_spec.title).align(FlexAlign::Start),
      1.0);

  hdr->right()->addChild(makeIconButton(IconId::Search, [this]() { toggleSearch(); }), 0.0);

  m_viewSeg = new Segmented();
  m_viewSeg->setOptions({QStringLiteral("List"), QStringLiteral("Grid")});
  m_viewSeg->setSelectedIndex(0);
  m_viewSeg->setControlHeight(T::ControlSize::Sm);
  m_viewSeg->setOnChanged([this](int idx) { setViewMode(idx == 1 ? ViewMode::Grid : ViewMode::List); });
  hdr->right()->addChild(m_viewSeg, 0.0);

  hdr->right()->addChild(makeIconButton(IconId::FolderPlus, [this]() { showNewFolderDialog(); }), 0.0);

  m_sortBtn = makeIconButton(IconId::ArrowUpDown, [this]() { openSortMenu(); });
  hdr->right()->addChild(m_sortBtn, 0.0);

  hdr->right()->addChild(makeIconButton(IconId::PanelRight, [this]() { togglePreviewPane(); }), 0.0);
}

void FileChooserApp::buildBody() {
  // Full-Height Split: Frosted Left Sidebar (y=0) | Opaque Right Pane
  auto* split = new SplitView(FlexDirection::Row);
  m_win->contentRoot()->addChild(split, 1.0);

  // Left Sidebar (shared lerp::kit::Sidebar, full-height frosted glass from y=0)
  ui::Sidebar()
      .ref(m_sidebar)
      .frosted(true)
      .selectionStyle(SidebarSelectionStyle::Neutral)
      .titleHeader(m_win, QStringLiteral("Files"));
  rebuildSidebar();

  HeaderBar* hdr = ui::HeaderBar()
      .heightPx(T::ControlSize::Header)
      .attachTo(m_win, /*showWindowControls=*/true);
  buildHeaderInto(hdr);

  auto makeColHdr = [this](const QString& text, SortKey key, qreal fixedW, TextAlign align, Label*& outLbl, qreal grow = 0.0) -> ui::Child {
    FlexItem* cell = ui::HStack()
        .padding(T::Space::Xxs, T::Space::Xs)
        .radius(T::Radius::Sm)
        .hover(ColorRole::SurfaceHigh)
        .align(FlexAlign::Center)
        .also([fixedW](FlexItem* f) {
          if (fixedW > 0.0) f->setFixedWidth(fixedW);
        })
        .onClick([this, key]() {
          if (m_sortKey == key) m_sortAsc = !m_sortAsc;
          else { m_sortKey = key; m_sortAsc = (key == SortKey::Name || key == SortKey::Type); }
          applyFilterAndSort();
        })
        .children(
            ui::Text(text)
                .ref(outLbl)
                .font(T::Type::Caption, QFont::DemiBold)
                .color(ColorRole::TextMuted)
                .align(align)
                .grow(1.0));
    return ui::Child(cell, grow);
  };

  // Recycled List View
  m_listView = new VirtualList();
  m_listView->setRowHeight(T::ControlSize::RowDefault);
  m_listView->setSpacing(T::Space::Xxs);
  m_listView->setRowFactory([this](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    auto row = std::make_unique<ListRow>();
    row->app = this;
    ListRow* raw = row.get();

    row->iconView = new ImageView();
    row->iconView->setFixedSize(T::Space::Xl, T::Space::Xl);
    row->iconView->setFit(ImageFit::Contain);

    ui::HStack(parent)
        .ref(row->root)
        .padding(T::Space::None, T::Space::Md + T::Space::Xxs)
        .spacing(T::Space::Sm + T::Space::Xxs)
        .align(FlexAlign::Center)
        .radius(T::Radius::Md)
        .hover(ColorRole::Surface)
        .also([this, raw](FlexItem* f) {
          f->setOnClickEx([this, raw](Qt::KeyboardModifiers mods, Qt::MouseButton) {
            onItemClicked(raw->idx, mods);
          });
          f->setOnDoubleClick([this, raw]() { onItemDoubleClicked(raw->idx); });
        })
        .children(
            row->iconView,
            ui::Text()
                .ref(row->nameLbl)
                .fontSize(T::Type::BodySm)
                .color(ColorRole::Text)
                .elide(TextElide::Right)
                .grow(1.0),
            ui::Text()
                .ref(row->typeLbl)
                .fontSize(T::Type::Label)
                .color(ColorRole::TextMuted)
                .elide(TextElide::Right)
                .fixedWidth(kTypeColW),
            ui::Text()
                .ref(row->sizeLbl)
                .fontSize(T::Type::Label)
                .color(ColorRole::TextMuted)
                .align(TextAlign::End)
                .fixedWidth(kSizeColW),
            ui::Text()
                .ref(row->modLbl)
                .fontSize(T::Type::Label)
                .color(ColorRole::TextMuted)
                .align(TextAlign::End)
                .fixedWidth(kModColW));
    return row;
  });

  // Recycled Grid View (3-line wrapped labels + dynamic column spacing)
  m_gridView = new VirtualGrid();
  const auto initGrid = gridMetricsForZoom(m_zoom);
  m_gridView->setCellSize(initGrid.cellW, initGrid.cellH);
  m_gridView->setSpacing(T::Space::Sm);
  m_gridView->setPadding(T::Space::Md);
  m_gridView->setVisible(false);
  m_gridView->setCellFactory([this, initGrid](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    auto cell = std::make_unique<GridCell>();
    cell->app = this;
    GridCell* raw = cell.get();

    cell->thumb = new ImageView();
    cell->thumb->setFixedSize(initGrid.iconDim, initGrid.iconDim);
    cell->thumb->setFit(ImageFit::Contain);
    cell->thumb->setRadius(T::Radius::Sm);

    ui::VStack(parent)
        .ref(cell->root)
        .clip(true)
        .padding(T::Space::Sm, T::Space::Xs)
        .spacing(T::Space::Xs)
        .align(FlexAlign::Center)
        .justify(FlexJustify::Start)
        .radius(T::Radius::Lg)
        .hover(ColorRole::Surface)
        .also([this, raw](FlexItem* f) {
          f->setOnClickEx([this, raw](Qt::KeyboardModifiers mods, Qt::MouseButton) {
            onItemClicked(raw->idx, mods);
          });
          f->setOnDoubleClick([this, raw]() { onItemDoubleClicked(raw->idx); });
        })
        .children(
            cell->thumb,
            ui::Text()
                .ref(cell->nameLbl)
                .fontSize(T::Type::Label)
                .color(ColorRole::Text)
                .align(TextAlign::Center)
                .wrap(true)
                .maxLines(3)
                .elide(TextElide::None)
                .fixedWidth(initGrid.textW));
    return cell;
  });

  m_previewImg = new ImageView();
  m_previewImg->setFixedSize(kPreviewInnerW, 140.0);
  m_previewImg->setFit(ImageFit::Contain);
  m_previewImg->setRadius(T::Radius::Md);

  // Right Pane: HeaderBar + Path/Search + List/Grid + Footer
  FlexItem* rightPane = ui::VStack()
      .bg(ColorRole::WindowBg, T::Radius::None)
      .children(
          hdr,
          // Path / Breadcrumb + Collapsible Search Bar
          ui::HStack()
              .bg(ColorRole::SurfaceLow, T::Radius::None)
              .padding(T::Space::Xs + T::Space::Xxs, T::Space::Md)
              .spacing(T::Space::Sm)
              .align(FlexAlign::Center)
              .minHeight(T::ControlSize::HeroBtn)
              .children(
                  ui::BreadcrumbBar()
                      .ref(m_crumbBar)
                      .onCrumbClicked([this](int, const QString& id) { navigateTo(id, true); })
                      .also([this](BreadcrumbBar* b) {
                        b->setBackground(ColorRole::Transparent, T::Radius::None);
                        b->setPadding(T::Space::None, T::Space::None);
                        b->setOnDoubleClick([this]() { togglePathEdit(true); });
                      })
                      .grow(1.0),
                  ui::Input(QStringLiteral("Enter folder path (Tab to complete)..."))
                      .ref(m_pathInput)
                      .leadingIcon(IconId::Folder)
                      .controlHeight(T::ControlSize::Md)
                      .visible(false)
                      .onAccepted([this]() { commitPathInput(); })
                      .onKeyPressed([this](int key, Qt::KeyboardModifiers mods) -> bool {
                        if (key == Qt::Key_Escape) {
                          togglePathEdit(false);
                          return true;
                        }
                        if (key == Qt::Key_Tab && mods == Qt::NoModifier) {
                          completePathInput();
                          return true;
                        }
                        return false;
                      })
                      .grow(1.0),
                  makeIconButton(IconId::Sliders, [this]() { togglePathEdit(true); },
                                 T::ControlSize::Sm, 13.0),
                  ui::SearchField(QStringLiteral("Filter in folder..."))
                      .ref(m_searchField)
                      .showZeroMatches(true)
                      .width(224.0)
                      .visible(false)
                      .onTextChanged([this](const QString& q) {
                        m_searchQuery = q.trimmed();
                        applyFilterAndSort();
                        if (!m_searchQuery.isEmpty() && !m_filtered.empty()) {
                          setSingleSelection(0, true, /*manual=*/false);
                        }
                      })
                      .onAccepted([this]() {
                        if (!m_filtered.empty()) {
                          const int idx = (m_cursorIdx >= 0 && m_cursorIdx < static_cast<int>(m_filtered.size())) ? m_cursorIdx : 0;
                          m_searchField->clearFocus();
                          onItemDoubleClicked(idx);
                        }
                      })
                      .onKeyPressed([this](int key, Qt::KeyboardModifiers) -> bool {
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
                      })),
          ui::Divider(false),
          // Right Content Area (List/Grid + Preview)
          ui::HStack()
              .bg(ColorRole::WindowBg, T::Radius::None)
              .grow(1.0)
              .children(
                  ui::VStack()
                      .bg(ColorRole::WindowBg, T::Radius::None)
                      .grow(1.0)
                      .children(
                          // Clickable Sortable List Header Row
                          ui::HStack()
                              .ref(m_listHeader)
                              .bg(ColorRole::SurfaceLow, T::Radius::None)
                              .padding(T::Space::Xs + T::Space::Xxs, T::Space::Md + T::Space::Xxs)
                              .spacing(T::Space::Sm + T::Space::Xxs)
                              .align(FlexAlign::Center)
                              .children(
                                  makeColHdr(QStringLiteral("↑ Name"), SortKey::Name, 0.0, TextAlign::Start, m_hdrNameLbl, 1.0),
                                  makeColHdr(QStringLiteral("Type"), SortKey::Type, kTypeColW, TextAlign::Start, m_hdrTypeLbl),
                                  makeColHdr(QStringLiteral("Size"), SortKey::Size, kSizeColW, TextAlign::End, m_hdrSizeLbl),
                                  makeColHdr(QStringLiteral("Modified"), SortKey::Modified, kModColW, TextAlign::End, m_hdrModLbl)),
                          ui::Divider(false).ref(m_listHdrSep),
                          // Native StatusPage Empty / Filtered State
                          ui::StatusPage(QStringLiteral("This Folder is Empty"))
                              .ref(m_emptyState)
                              .compact(true)
                              .icon(IconId::Folder, ColorRole::TextMuted)
                              .visible(false)
                              .grow(1.0),
                          ui::Child(m_listView, 1.0),
                          ui::Child(m_gridView, 1.0)),
                  // Collapsible Right Preview Pane (F8)
                  ui::Divider(true).ref(m_previewSep).visible(false),
                  ui::VStack()
                      .ref(m_previewPane)
                      .bg(ColorRole::SurfaceLow, T::Radius::None)
                      .fixedWidth(kPreviewPaneW)
                      .padding(T::Space::Lg, T::Space::Md + T::Space::Xxs)
                      .spacing(T::Space::Sm + T::Space::Xxs)
                      .align(FlexAlign::Center)
                      .visible(false)
                      .children(
                          m_previewImg,
                          ui::Text()
                              .ref(m_previewName)
                              .font(T::Type::BodySm, QFont::DemiBold)
                              .color(ColorRole::Text)
                              .align(TextAlign::Center)
                              .elide(TextElide::Right)
                              .fixedWidth(kPreviewInnerW),
                          ui::Text()
                              .ref(m_previewMeta)
                              .fontSize(T::Type::Caption)
                              .color(ColorRole::TextMuted)
                              .elide(TextElide::Right)
                              .fixedWidth(kPreviewInnerW),
                          ui::Text()
                              .ref(m_previewText)
                              .fontSize(T::Type::Caption)
                              .mono(true)
                              .color(ColorRole::TextMuted)
                              .wrap(true)
                              .maxLines(12)
                              .fixedWidth(kPreviewInnerW)
                              .grow(1.0))));

  buildFooterInto(rightPane);
  split->setFirstPane(m_sidebar, 214.0, 175.0, 300.0);
  split->setSecondPane(rightPane);
}

void FileChooserApp::buildFooterInto(FlexItem* parentPane) {
  parentPane->addChild(ui::Divider(false), 0.0);

  // Bottom Action Bar: [Filter Combo] [Choices Button] [Status] ... [Cancel] [Accept]
  FlexItem* actRow = ui::HStack()
      .align(FlexAlign::Center)
      .spacing(T::Space::Sm);

  if (!m_spec.filters.empty()) {
    std::vector<QString> opts;
    opts.reserve(m_spec.filters.size() + 1);
    for (const auto& f : m_spec.filters) opts.push_back(f.name);
    opts.push_back(QStringLiteral("All Files"));

    actRow->addChild(
        ui::Combo(opts)
            .ref(m_filterCombo)
            .selectedIndex(std::clamp(m_activeFilterIdx, 0, static_cast<int>(m_spec.filters.size()) - 1))
            .controlHeight(T::ControlSize::Md)
            .onChanged([this](int idx) {
              if (idx >= static_cast<int>(m_spec.filters.size())) {
                m_showAllOverride = true;
              } else {
                m_showAllOverride = false;
                m_activeFilterIdx = idx;
              }
              applyFilterAndSort();
            }),
        0.0);
  }

  if (!m_spec.choices.empty()) {
    Button* chBtn = nullptr;
    ui::Btn(QStringLiteral("Options"))
        .ref(chBtn)
        .icon(IconId::Sliders)
        .iconSize(14.0)
        .variant(ButtonVariant::Utility)
        .radius(T::Radius::Md)
        .controlHeight(T::ControlSize::Md)
        .fixedWidth(98.0)
        .onClick([this, chBtn]() { openChoicesPopover(chBtn); });
    actRow->addChild(chBtn, 0.0);
  }

  actRow->addChild(
      ui::HStack()
          .padding(T::Space::None, T::Space::Xs + T::Space::Xxs)
          .children(
              ui::Text()
                  .ref(m_statusLbl)
                  .fontSize(T::Type::Label)
                  .color(ColorRole::TextMuted)
                  .elide(TextElide::Right)
                  .grow(1.0)),
      1.0);

  actRow->addChild(
      ui::Btn(QStringLiteral("Cancel"))
          .variant(ButtonVariant::Utility)
          .radius(T::Radius::Md)
          .controlHeight(T::ControlSize::Md)
          .fixedWidth(84.0)
          .onClick([this]() { m_win->close(); }),
      0.0);

  actRow->addChild(
      ui::Btn(m_spec.acceptLabel)
          .ref(m_acceptBtn)
          .variant(ButtonVariant::Primary)
          .radius(T::Radius::Md)
          .controlHeight(T::ControlSize::Md)
          .fixedWidth(96.0)
          .onClick([this]() { acceptSelection(); }),
      0.0);

  parentPane->addChild(
      ui::VStack()
          .bg(ColorRole::SurfaceLow, T::Radius::None)
          .padding(T::Space::Sm + T::Space::Xxs, T::Space::Md + T::Space::Xxs)
          .spacing(T::Space::Sm)
          .children(
              // Save-mode filename row
              ui::When(m_spec.mode == QLatin1String("save"), [this]() {
                m_restoreNameBtn = makeIconButton(IconId::Reset, [this]() {
                  if (m_saveNameField) {
                    m_saveNameField->setText(m_spec.currentName);
                    focusSaveFilenameStem();
                  }
                }, T::ControlSize::Md, 14.0, ButtonVariant::Subtle);
                m_restoreNameBtn->setVisibleInLayout(false);

                return ui::HStack()
                    .align(FlexAlign::Center)
                    .spacing(T::Space::Sm + T::Space::Xxs)
                    .children(
                        ui::Text(QStringLiteral("Name:"))
                            .font(T::Type::BodySm, QFont::Medium)
                            .color(ColorRole::Text),
                        ui::Input(QStringLiteral("Enter file name..."))
                            .ref(m_saveNameField)
                            .text(m_spec.currentName)
                            .controlHeight(T::ControlSize::Md)
                            .onTextChanged([this](const QString&) { syncAcceptState(); })
                            .onAccepted([this]() { acceptSelection(); })
                            .onKeyPressed([this](int key, Qt::KeyboardModifiers) -> bool {
                              // Escape inside Save filename field returns focus to file list.
                              if (key == Qt::Key_Escape) {
                                m_saveNameField->clearFocus();
                                return true;
                              }
                              return false;
                            })
                            .grow(1.0),
                        m_restoreNameBtn);
              }),
              actRow),
      0.0);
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
