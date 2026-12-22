// Context menus, Open With menu, View Options popover, Overflow menu,
// New Document templates, and terminal launch helpers.
#include "FilesApp.hpp"

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QProcess>
#include <QStandardPaths>

#include <algorithm>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

std::vector<QString> listTemplatesSync() {
  std::vector<QString> out;
  QString tplDir = QStandardPaths::writableLocation(QStandardPaths::TemplatesLocation);
  if (tplDir.isEmpty()) tplDir = QDir::homePath() + QStringLiteral("/Templates");
  const QDir d(tplDir);
  if (!d.exists()) return out;
  const auto list = d.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase);
  for (const QFileInfo& fi : list) {
    if (!fi.fileName().startsWith(QLatin1Char('.'))) out.push_back(fi.absoluteFilePath());
  }
  return out;
}

QPair<QString, QString> FilesApp::detectTerminal() {
  const QString envTerm = qEnvironmentVariable("TERMINAL").trimmed();
  if (!envTerm.isEmpty() && !QStandardPaths::findExecutable(envTerm).isEmpty()) {
    return {envTerm, QFileInfo(envTerm).baseName()};
  }
  static const std::pair<const char*, const char*> kTerms[] = {
      {"kitty", "Kitty"},
      {"ghostty", "Ghostty"},
      {"alacritty", "Alacritty"},
      {"foot", "Foot"},
      {"wezterm", "WezTerm"},
      {"konsole", "Konsole"},
      {"kgx", "Console"},
      {"gnome-terminal", "Terminal"},
      {"xfce4-terminal", "Terminal"},
      {"xterm", "XTerm"},
  };
  for (const auto& [bin, label] : kTerms) {
    if (!QStandardPaths::findExecutable(QString::fromLatin1(bin)).isEmpty()) {
      return {QString::fromLatin1(bin), QString::fromLatin1(label)};
    }
  }
  return {{}, QStringLiteral("Terminal")};
}

void FilesApp::openTerminalInDir(const QString& targetDir) {
  const QString dir = (targetDir.isEmpty() || isVirtualDir(targetDir) || !QFileInfo(targetDir).isDir())
      ? QDir::homePath()
      : targetDir;
  const auto [bin, label] = detectTerminal();
  if (!bin.isEmpty() && QProcess::startDetached(bin, {}, dir)) return;
  m_win->showToast(QStringLiteral("No terminal emulator found"), ToastTone::Warning);
}

void FilesApp::openTerminalHere() {
  openTerminalInDir(m_currentDir);
}

void FilesApp::createDocumentFromTemplate(const QString& templatePath) {
  if (isVirtualDir(m_currentDir) || isTrashDir() || m_currentDir.isEmpty() || !m_engine) return;
  const QFileInfo tfi(templatePath);
  const QString dest = uniqueDestPath(m_currentDir, tfi.fileName(), false);
  m_engine->startTransfer({templatePath}, m_currentDir, false);
  (void)dest;
}

void FilesApp::openNewDocumentMenu(QPointF pos) {
  if (!m_engine) {
    promptNewDocument();
    return;
  }
  auto disp = m_disp;
  m_engine->loadTemplates([disp, pos](luciole::TemplateListing listing) {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FilesApp* self = disp->owner.data();
    if (listing.items.empty()) {
      self->promptNewDocument();
      return;
    }
    std::vector<MenuItem> items;
    items.push_back({QStringLiteral("Empty Text File…"), {}, IconId::FileText, false, false, true, false,
                     [self]() { self->promptNewDocument(); }});
    items.push_back(MenuItem::makeSeparator());
    for (const auto& tpl : listing.items) {
      const QString label = QString::fromStdString(tpl.label.empty() ? tpl.name : tpl.label);
      const QString fileName = QString::fromStdString(tpl.name);
      items.push_back({label, {}, IconId::LayoutTemplate, false, false, true, false,
                       [self, tpl, fileName]() {
                         if (!self->m_engine || self->isVirtualDir(self->m_currentDir) || self->isTrashDir()) return;
                         const QString unique = QFileInfo(uniqueDestPath(self->m_currentDir, fileName, false)).fileName();
                         self->m_engine->createFromTemplate(self->m_currentDir, tpl, unique);
                       }});
    }
    showContextMenu(self->m_win, pos, items, 224.0);
  });
}

void FilesApp::openCurrentFolderMenu() {
  const QPointF anchor = m_pathMenuBtn->mapToScene(QPointF(m_pathMenuBtn->width() - 248.0, m_pathMenuBtn->height() + Tokens::Space::Sm));
  openCurrentFolderMenuAt(anchor, true);
}

void FilesApp::openCurrentFolderMenuAt(QPointF pos, bool /*highlightPathBtn*/) {
  const bool realDir = (!m_currentDir.isEmpty() && m_currentDir != recentVirtualPath());
  const bool canPaste = realDir && !isTrashDir() && hasClipboardFiles();
  const bool bookmarked = realDir && isBookmarked(m_currentDir);
  const auto [termBin, termLabel] = detectTerminal();

  std::vector<MenuItem> items;
  if (isTrashDir()) {
    items.push_back({QStringLiteral("Empty Trash…"), {}, IconId::Trash, false, true, !m_entries.isEmpty(), false,
                     [this]() { confirmEmptyTrash(); }});
    items.push_back(MenuItem::makeSeparator());
  } else {
    items.push_back({QStringLiteral("New Folder…"), QStringLiteral("Shift+Ctrl+N"), IconId::FolderPlus, false, false, realDir, false,
                     [this]() { promptNewFolder(); }});
    items.push_back({QStringLiteral("New Document…"), {}, IconId::FileText, false, false, realDir, false,
                     [this, pos]() { openNewDocumentMenu(pos); }});
    items.push_back({QStringLiteral("Open With…"), {}, IconId::Play, false, false, realDir, false,
                     [this, pos]() { openWithAppsMenu({m_currentDir}, QStringLiteral("inode/directory"), pos); }});
    items.push_back(MenuItem::makeSeparator());
  }
  items.push_back({QStringLiteral("Reload"), QStringLiteral("F5"), IconId::Refresh, false, false, true, false,
                   [this]() { reloadDir(); }});
  items.push_back({bookmarked ? QStringLiteral("Remove from Bookmarks") : QStringLiteral("Add to Bookmarks"),
                   QStringLiteral("Ctrl+D"), IconId::Bookmark, false, false, realDir && !isTrashDir(), false,
                   [this]() { toggleBookmarkForPath(m_currentDir); }});
  items.push_back({QStringLiteral("Copy Location"), {}, IconId::Copy, false, false, realDir, false,
                   [this]() {
                     if (auto* cb = QGuiApplication::clipboard()) cb->setText(m_currentDir);
                     m_win->showToast(QStringLiteral("Copied folder location"), ToastTone::Neutral, 1800);
                   }});
  items.push_back(MenuItem::makeSeparator());
  items.push_back({QStringLiteral("Paste"), QStringLiteral("Ctrl+V"), IconId::Download, false, false, canPaste, false,
                   [this]() { pasteFromClipboard(); }});
  items.push_back({QStringLiteral("Select All"), QStringLiteral("Ctrl+A"), IconId::CircleCheck, false, false, !m_filtered.empty(), false,
                   [this]() { selectAllFiltered(); }});
  items.push_back(MenuItem::makeSeparator());
  items.push_back({QStringLiteral("Analyze Disk Usage…"), {}, IconId::HardDrive, false, false,
                   realDir && !isTrashDir() && !isRemoteDir(), false,
                   [this]() { openDiskUsageForDir(m_currentDir); }});
  items.push_back({QStringLiteral("Open %1 Here").arg(termLabel), QStringLiteral("Ctrl+."), IconId::Terminal, false, false,
                   realDir && !termBin.isEmpty(), false, [this]() { openTerminalHere(); }});
  items.push_back(MenuItem::makeSeparator());
  items.push_back({QStringLiteral("Properties"), QStringLiteral("Alt+Return"), IconId::Info, false, false, realDir, false,
                   [this]() {
                     showPropertiesForPath(m_currentDir, QStringLiteral("Folder"), QStringLiteral("inode/directory"),
                                           QStringLiteral("%1 items").arg(m_entries.size()));
                   }});
  showContextMenu(m_win, pos, items, 248.0);
}

void FilesApp::openCompactItemMenu(int slot, int idx, QPointF pos) {
  const auto* ep = entryForCompactSlot(slot, idx);
  if (!ep) return;
  const QString path = ep->path;
  const bool isDir = ep->isDir;
  std::vector<MenuItem> items;
  items.push_back({isDir ? QStringLiteral("Open") : QStringLiteral("Open"), {}, isDir ? IconId::Folder : IconId::FileText,
                   false, false, true, false,
                   [this, slot, idx]() { onCompactRowActivated(slot, idx); }});
  if (isDir) {
    items.push_back({QStringLiteral("Open in New Tab"), {}, IconId::Plus, false, false, true, false,
                     [this, path]() { openNewTab(path, true); }});
  }
  if (slot == 3 && !isVirtualDir(m_currentDir)) {
    items.push_back(MenuItem::makeSeparator());
    items.push_back({QStringLiteral("Copy to Main Pane"), {}, IconId::Copy, false, false, true, false,
                     [this, path]() { transferPathsToDir({path}, m_currentDir, false); }});
    items.push_back({QStringLiteral("Move to Main Pane"), {}, IconId::ArrowLeft, false, false, true, false,
                     [this, path]() { transferPathsToDir({path}, m_currentDir, true); }});
  }
  items.push_back(MenuItem::makeSeparator());
  items.push_back({QStringLiteral("Copy Path"), {}, IconId::Copy, false, false, true, false,
                   [this, path]() {
                     if (auto* cb = QGuiApplication::clipboard()) cb->setText(path);
                     m_win->showToast(QStringLiteral("Copied path"), ToastTone::Neutral, 1600);
                   }});
  items.push_back({QStringLiteral("Properties"), {}, IconId::Info, false, false, true, false,
                   [this, ep = *ep]() {
                     showPropertiesForPath(ep.path, ep.typeText, ep.mimeType,
                                           ep.isDir ? ep.sizeText : QStringLiteral("%1 (%2 bytes)").arg(ep.sizeText).arg(ep.sizeBytes));
                   }});
  showContextMenu(m_win, pos, items, 212.0);
}

// Menus (Item Context, Real GIO Open With…, Sort, Overflow Menu)
void FilesApp::openWithAppsMenu(const std::vector<QString>& paths, const QString& mimeType, QPointF pos) {
  if (paths.empty()) return;
  std::vector<std::string> stdPaths;
  stdPaths.reserve(paths.size());
  for (const QString& p : paths) stdPaths.push_back(p.toStdString());
  const std::string mime = mimeType.isEmpty() ? std::string("application/octet-stream") : mimeType.toStdString();
  const auto apps = lerp::files::gio::listAppsForMime(mime);

  std::vector<MenuItem> items;
  if (apps.empty()) {
    items.push_back({QStringLiteral("System Default"), {}, IconId::Play, false, false, true, false,
                     [this, first = stdPaths.front()]() {
                       std::string err;
                       if (!lerp::files::gio::launchPath(first, &err)) {
                         m_win->showToast(err.empty() ? QStringLiteral("No default app registered")
                                                      : QString::fromStdString(err),
                                          ToastTone::Warning, 3000);
                       }
                     }});
  } else {
    for (const auto& a : apps) {
      const QString label = QString::fromStdString(a.name)
          + (a.isDefault ? QStringLiteral(" (Default)") : QString());
      const std::string appId = a.id;
      items.push_back({label, {}, IconId::Play, a.isDefault, false, true, false,
                       [this, appId, stdPaths]() {
                         std::string err;
                         if (!lerp::files::gio::launchPathsWithAppId(appId, stdPaths, &err)) {
                           m_win->showToast(err.empty() ? QStringLiteral("Failed to launch application")
                                                        : QString::fromStdString(err),
                                            ToastTone::Danger, 3200);
                         }
                       }});
    }
    if (apps.size() > 1 && !mimeType.isEmpty()) {
      items.push_back(MenuItem::makeSeparator());
      items.push_back({QStringLiteral("Set Default Application…"), {}, IconId::Sliders, false, false, true, false,
                       [this, apps, mime, pos]() {
                         std::vector<MenuItem> defItems;
                         for (const auto& a : apps) {
                           defItems.push_back({QString::fromStdString(a.name), {}, IconId::Check, a.isDefault, false, true, false,
                                               [this, id = a.id, name = QString::fromStdString(a.name), mime]() {
                                                 std::string err;
                                                 if (lerp::files::gio::setDefaultAppForMime(id, mime, &err)) {
                                                   m_win->showToast(QStringLiteral("Default app set to %1").arg(name),
                                                                    ToastTone::Success, 2400);
                                                 } else {
                                                   m_win->showToast(QStringLiteral("Could not update default app"),
                                                                    ToastTone::Danger, 2800);
                                                 }
                                               }});
                         }
                         showContextMenu(m_win, pos, defItems, 236.0);
                       }});
    }
  }
  items.push_back(MenuItem::makeSeparator());
  items.push_back({QStringLiteral("Other Application…"), {}, IconId::Search, false, false, true, false,
                   [this, stdPaths, mime]() { showAllAppsChooser(stdPaths, mime); }});
  showContextMenu(m_win, pos, items, 244.0);
}

void FilesApp::openItemMenu(int rowIdx, QPointF pos) {
  if (rowIdx < 0 || rowIdx >= static_cast<int>(m_filtered.size())) return;
  const auto e = m_entries[m_filtered[static_cast<std::size_t>(rowIdx)]];
  const std::vector<QString> sel = selectedPaths();
  const bool multi = sel.size() > 1;
  const QString path = e.path;
  const bool isDir = e.isDir;
  const bool inTrash = isTrashDir();
  const bool realDir = (!m_currentDir.isEmpty() && m_currentDir != recentVirtualPath());

  std::vector<MenuItem> items;
  if (!inTrash) {
    items.push_back({isDir && !multi ? QStringLiteral("Open Folder") : QStringLiteral("Open"), QStringLiteral("Enter"),
                     isDir ? IconId::Folder : IconId::FileText, false, false, true, false,
                     [this, path, isDir, sel, multi]() {
                       if (!multi) {
                         if (isDir) navigateTo(path, true);
                         else lerp::files::gio::launchPath(path.toStdString());
                       } else {
                         for (const QString& p : sel) {
                           if (!QFileInfo(p).isDir()) lerp::files::gio::launchPath(p.toStdString());
                         }
                       }
                     }});
    if (!multi && isDir) {
      items.push_back({QStringLiteral("Open in New Tab"), QStringLiteral("Ctrl+Enter"), IconId::Plus, false, false, true, false,
                       [this, path]() { openNewTab(path, true); }});
      items.push_back({QStringLiteral("Open in Split View"), {}, IconId::Columns2, false, false, true, false,
                       [this, path]() { openDirInSplitPane(path); }});
      items.push_back({QStringLiteral("Open Terminal Here"), {}, IconId::Terminal, false, false, true, false,
                       [this, path]() { openTerminalInDir(path); }});
    }
    if (!multi && !isDir && e.isExecutable) {
      const bool isScript = lerp::files::isTextPreviewable(QFileInfo(e.name).suffix().toLower(), e.mimeType);
      items.push_back({QStringLiteral("Run as a Program"), {}, IconId::Terminal, false, false, true, false,
                       [this, path, isScript]() { runExecutableFile(path, isScript); }});
    }
    if (!multi && (!e.origPath.isEmpty() || m_currentDir == recentVirtualPath())) {
      items.push_back({QStringLiteral("Open Containing Folder"), QStringLiteral("Ctrl+Alt+O"), IconId::Folder, false, false, true, false,
                       [this]() { openContainingFolderForSelected(); }});
    }
    if (!multi && e.isSymlink && !e.isBrokenSymlink) {
      items.push_back({QStringLiteral("Show Link Target"), {}, IconId::ArrowRight, false, false, true, false,
                       [this, path]() {
                         const QString target = QFileInfo(path).symLinkTarget();
                         if (!target.isEmpty()) {
                           const QFileInfo tfi(target);
                           m_pendingSelectPath = target;
                           navigateTo(tfi.isDir() ? target : tfi.absolutePath(), true);
                         }
                       }});
    }
    items.push_back({QStringLiteral("Open With…"), {}, IconId::Play, false, false, true, false,
                     [this, sel, mime = e.mimeType, pos]() {
                       openWithAppsMenu(sel, mime, pos);
                     }});
    items.push_back(MenuItem::makeSeparator());
    items.push_back({QStringLiteral("Cut"), QStringLiteral("Ctrl+X"), IconId::ArrowRight, false, false, true, false,
                     [this]() { copySelectedToClipboard(true); }});
    items.push_back({QStringLiteral("Copy"), QStringLiteral("Ctrl+C"), IconId::Copy, false, false, true, false,
                     [this]() { copySelectedToClipboard(false); }});
    if (m_splitPaneOpen && !m_splitDir.isEmpty()) {
      items.push_back({QStringLiteral("Copy to Other Pane"), QStringLiteral("Shift+F5"), IconId::Columns2, false, false, true, false,
                       [this]() { transferSelectedToSplitPane(false); }});
      items.push_back({QStringLiteral("Move to Other Pane"), QStringLiteral("Shift+F6"), IconId::ArrowRight, false, false, true, false,
                       [this]() { transferSelectedToSplitPane(true); }});
    }
    if (!multi && isDir && hasClipboardFiles()) {
      items.push_back({QStringLiteral("Paste Into Folder"), {}, IconId::Download, false, false, true, false,
                       [this, path]() { pasteIntoDir(path); }});
    }
    if (realDir) {
      items.push_back({QStringLiteral("Duplicate"), {}, IconId::Layers, false, false, true, false,
                       [this]() { duplicateSelected(); }});
      items.push_back({QStringLiteral("Create Link"), QStringLiteral("Ctrl+M"), IconId::Share, false, false, true, false,
                       [this]() { createLinkForSelected(); }});
    }
    items.push_back({multi ? QStringLiteral("Batch Rename…") : QStringLiteral("Rename…"),
                     QStringLiteral("F2"), IconId::Type, false, false, true, false,
                     [this]() { promptRenameSelected(); }});
    if (realDir) {
      items.push_back({QStringLiteral("Compress…"), {}, IconId::Archive, false, false, true, false,
                       [this]() { promptCompressSelected(); }});
    }
    if (!multi && !isDir && isExtractableArchiveName(e.name)) {
      items.push_back({QStringLiteral("Browse Archive…"), {}, IconId::Archive, false, false, true, false,
                       [this, path]() { openArchiveBrowser(path); }});
      items.push_back({QStringLiteral("Extract Here"), {}, IconId::Download, false, false, true, false,
                       [this, path]() { extractArchiveHere(path); }});
    }
    items.push_back(MenuItem::makeSeparator());
    items.push_back({QStringLiteral("Copy Path"), {}, IconId::Copy, false, false, true, false,
                     [this, sel]() {
                       QStringList lines;
                       for (const QString& p : sel) lines.append(p);
                       if (auto* cb = QGuiApplication::clipboard()) cb->setText(lines.join(QLatin1Char('\n')));
                       m_win->showToast(QStringLiteral("Copied path"), ToastTone::Neutral, 1600);
                     }});
    if (!multi && isDir) {
      const bool bm = isBookmarked(path);
      items.push_back({bm ? QStringLiteral("Remove from Bookmarks") : QStringLiteral("Add to Bookmarks"),
                       {}, IconId::Bookmark, false, false, true, false,
                       [this, path]() { toggleBookmarkForPath(path); }});
    }
    items.push_back(MenuItem::makeSeparator());
    items.push_back({QStringLiteral("Move to Trash"), QStringLiteral("Del"), IconId::Trash, false, true, true, false,
                     [this]() { trashSelected(); }});
    items.push_back({QStringLiteral("Delete Permanently"), QStringLiteral("Shift+Del"), IconId::Trash, false, true, true, false,
                     [this]() { permanentDeleteSelected(); }});
  } else {
    items.push_back({QStringLiteral("Restore from Trash"), {}, IconId::Reset, false, false, true, false,
                     [this]() { restoreSelectedFromTrash(); }});
    items.push_back(MenuItem::makeSeparator());
    items.push_back({QStringLiteral("Delete Permanently"), QStringLiteral("Del"), IconId::Trash, false, true, true, false,
                     [this]() { permanentDeleteSelected(); }});
  }
  items.push_back(MenuItem::makeSeparator());
  if (!inTrash && !isRemoteDir() && !isNetworkDir()) {
    items.push_back({QStringLiteral("Permissions & ACLs…"), {}, IconId::Sliders, false, false, true, false,
                     [this]() { openPermissionsSheetForSelected(); }});
  }
  items.push_back({QStringLiteral("Properties"), QStringLiteral("Alt+Enter"), IconId::Info, false, false, true, false,
                   [this]() { showPropertiesSelected(); }});
  showContextMenu(m_win, pos, items, 232.0);
}

void FilesApp::openWithMenu() {
  const auto* e = findSelectedEntry();
  if (!e) return;
  const QPointF pos = m_prevOpenWithBtn->mapToScene(QPointF(-32.0, -180.0));
  openWithAppsMenu({e->path}, e->mimeType, pos);
}

void FilesApp::openViewOptionsPopover() {
  constexpr qreal kPopW = 264.0;
  auto* pop = new FlexItem(FlexDirection::Column);
  pop->setBackground(ColorRole::PopoverBg, Tokens::Radius::Card);
  pop->setPadding(Tokens::Space::Sm, Tokens::Space::Sm);
  pop->setSpacing(Tokens::Space::Xs);
  pop->setFixedWidth(kPopW);

  // Row 1: Icon Size (-) / (+) (stays open so you can step smoothly)
  auto* zoomRow = new FlexItem(FlexDirection::Row);
  zoomRow->setPadding(Tokens::Space::Xs, Tokens::Space::Sm + Tokens::Space::Xxs);
  zoomRow->setSpacing(Tokens::Space::Sm);
  zoomRow->setAlign(FlexAlign::Center);
  auto* zoomLbl = new Label();
  zoomLbl->setText(QStringLiteral("Icon Size"));
  zoomLbl->setFontSize(Tokens::Type::BodySm);
  zoomLbl->setColorRole(ColorRole::Text);
  zoomRow->addChild(zoomLbl, 1.0);

  auto* zoomOutBtn = makeIconButton(IconId::Minus, nullptr, Tokens::ControlSize::Xs, 13.0, ButtonVariant::Subtle, true);
  auto* zoomInBtn = makeIconButton(IconId::Plus, nullptr, Tokens::ControlSize::Xs, 13.0, ButtonVariant::Subtle, true);
  auto syncZoomBtns = [this, zoomOutBtn, zoomInBtn]() {
    zoomOutBtn->setEnabled(m_zoom > 0.68);
    zoomInBtn->setEnabled(m_zoom < 1.78);
  };
  zoomOutBtn->setOnClick([this, syncZoomBtns]() {
    stepZoom(-0.15);
    syncZoomBtns();
  });
  zoomInBtn->setOnClick([this, syncZoomBtns]() {
    stepZoom(0.15);
    syncZoomBtns();
  });
  syncZoomBtns();
  zoomRow->addChild(zoomOutBtn, 0.0);
  zoomRow->addChild(zoomInBtn, 0.0);
  pop->addChild(zoomRow, 0.0);

  pop->addChild(new Divider(false), 0.0);

  // Section: Sort
  auto* sortHdr = new FlexItem(FlexDirection::Row);
  sortHdr->setPadding(Tokens::Space::Xs, Tokens::Space::Sm + Tokens::Space::Xxs);
  auto* sortHdrLbl = new Label();
  sortHdrLbl->setText(QStringLiteral("Sort"));
  sortHdrLbl->setFontSize(Tokens::Type::Caption);
  sortHdrLbl->setFontWeight(QFont::DemiBold);
  sortHdrLbl->setColorRole(ColorRole::TextMuted);
  sortHdr->addChild(sortHdrLbl, 1.0);
  pop->addChild(sortHdr, 0.0);

  auto addCheckItem = [this, pop](const QString& label, const QString& shortcut, bool active, std::function<void()> onClick) {
    auto* row = new FlexItem(FlexDirection::Row);
    row->setPadding(Tokens::Space::Xs + Tokens::Space::Xxs, Tokens::Space::Sm + Tokens::Space::Xxs);
    row->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);
    row->setAlign(FlexAlign::Center);
    row->setRadius(Tokens::Radius::Md);
    row->setHoverRole(ColorRole::Surface);

    auto* icSlot = new FlexItem(FlexDirection::Row);
    icSlot->setFixedWidth(Tokens::Space::Lg);
    icSlot->setFixedHeight(Tokens::Space::Lg);
    icSlot->setAlign(FlexAlign::Center);
    icSlot->setJustify(FlexJustify::Center);
    if (active) {
      auto* ck = new Icon();
      ck->setIcon(IconId::Check);
      ck->setSize(14.0);
      ck->setColorRole(ColorRole::Text);
      icSlot->addChild(ck, 0.0);
    }
    row->addChild(icSlot, 0.0);

    auto* lbl = new Label();
    lbl->setText(label);
    lbl->setFontSize(Tokens::Type::BodySm);
    lbl->setFontWeight(active ? QFont::Medium : QFont::Normal);
    lbl->setColorRole(ColorRole::Text);
    row->addChild(lbl, 1.0);

    if (!shortcut.isEmpty()) {
      auto* sc = new Label();
      sc->setText(shortcut);
      sc->setFontSize(Tokens::Type::Caption);
      sc->setColorRole(ColorRole::TextMuted);
      row->addChild(sc, 0.0);
    }

    row->setOnClick([this, cb = std::move(onClick)]() {
      cb();
      m_win->hideOverlay();
    });
    pop->addChild(row, 0.0);
  };

  auto addSortOpt = [this, &addCheckItem](const QString& label, SortKey key, bool asc) {
    addCheckItem(label, {}, m_sortKey == key && m_sortAsc == asc, [this, key, asc]() {
      m_sortKey = key;
      m_sortAsc = asc;
      applyFilterAndSort();
      savePreferences();
    });
  };

  addSortOpt(QStringLiteral("A–Z"), SortKey::Name, true);
  addSortOpt(QStringLiteral("Z–A"), SortKey::Name, false);
  addSortOpt(QStringLiteral("Last Modified"), SortKey::Modified, false);
  addSortOpt(QStringLiteral("First Modified"), SortKey::Modified, true);
  addSortOpt(QStringLiteral("Size"), SortKey::Size, false);
  addSortOpt(QStringLiteral("Type"), SortKey::Type, true);

  pop->addChild(new Divider(false), 0.0);

  addCheckItem(QStringLiteral("Show Hidden Files"), QStringLiteral("Ctrl+H"), m_showHidden, [this]() { toggleHidden(); });
  addCheckItem(QStringLiteral("Folders Before Files"), {}, m_foldersFirst, [this]() {
    m_foldersFirst = !m_foldersFirst;
    applyFilterAndSort();
    savePreferences();
  });

  pop->addChild(new Divider(false), 0.0);

  // Native ToggleGroup View Mode Switcher (Grid | List | Columns)
  auto* viewToggle = new ToggleGroup();
  viewToggle->setOptions({
      {QStringLiteral("grid"), QStringLiteral("Grid"), IconId::Grid},
      {QStringLiteral("list"), QStringLiteral("List"), IconId::ListView},
      {QStringLiteral("cols"), QStringLiteral("Cols"), IconId::Columns3},
  });
  const int curViewIdx = (m_viewMode == ViewMode::Grid) ? 0 : (m_viewMode == ViewMode::List ? 1 : 2);
  viewToggle->setSelectedIndex(curViewIdx, true);
  viewToggle->setOnChanged([this](const std::vector<int>& idxs) {
    if (idxs.empty()) return;
    const int sel = idxs.front();
    setViewMode(sel == 0 ? ViewMode::Grid : (sel == 1 ? ViewMode::List : ViewMode::Columns));
    m_win->hideOverlay();
  });
  pop->addChild(viewToggle, 0.0);

  pop->relayout(true);
  m_viewMenuBtn->setActive(true);
  m_viewSplitPill->setBackground(ColorRole::Surface, Tokens::Radius::Lg);
  const QPointF anchor = m_viewSplitPill->mapToScene(QPointF(m_viewSplitPill->width() - kPopW, m_viewSplitPill->height() + Tokens::Space::Xs + Tokens::Space::Xxs));
  const QPointF clamped(std::clamp(anchor.x(), Tokens::Space::Md, std::max<qreal>(Tokens::Space::Md, m_win->width() - kPopW - Tokens::Space::Md)), anchor.y());
  m_win->showOverlay(pop, clamped, false, [this]() {
    if (m_viewMenuBtn) m_viewMenuBtn->setActive(false);
    if (m_viewSplitPill) m_viewSplitPill->setBackground(ColorRole::Transparent, Tokens::Radius::Lg);
  });
}

void FilesApp::openOverflowMenu() {
  const QPointF pos = m_menuBtn->mapToScene(QPointF(-200.0, m_menuBtn->height() + 6.0));
  const bool canNewFolder = (!m_currentDir.isEmpty() && m_currentDir != recentVirtualPath() && !isTrashDir());
  showContextMenu(m_win, pos, {
      {QStringLiteral("New Folder…"), QStringLiteral("Ctrl+Shift+N"), IconId::FolderPlus, false, false, canNewFolder, false,
       [this]() { promptNewFolder(); }},
      {QStringLiteral("New Tab"), QStringLiteral("Ctrl+T"), IconId::Plus, false, false, true, false,
       [this]() { openNewTab(m_currentDir == recentVirtualPath() ? QDir::homePath() : m_currentDir, true); }},
      {QStringLiteral("Split View"), QStringLiteral("F3"), IconId::Columns2, m_splitPaneOpen, false, true, false,
       [this]() { toggleSplitPane(); }},
      {QStringLiteral("Connect to Server…"), {}, IconId::Globe, false, false, true, false,
       [this]() { promptConnectToServer(); }},
      MenuItem::makeSeparator(),
      {QStringLiteral("File Operations…"), {}, IconId::Layers, false, false, true, false,
       [this]() { openOperationsSheet(); }},
      {QStringLiteral("Analyze Disk Usage…"), {}, IconId::HardDrive, false, false, canNewFolder && !isRemoteDir(), false,
       [this]() { openDiskUsageForDir(m_currentDir); }},
      MenuItem::makeSeparator(),
      {QStringLiteral("Search Files"), QStringLiteral("Ctrl+F"), IconId::Search, false, false, true, false,
       [this]() { openSearchBar({}, true); }},
      {QStringLiteral("Selection Mode"), {}, IconId::CircleCheck, m_selectMode, false, true, false,
       [this]() { toggleSelectMode(); }},
      MenuItem::makeSeparator(),
      {QStringLiteral("Refresh"), QStringLiteral("F5"), IconId::Refresh, false, false, true, false,
       [this]() { reloadDir(); }},
      {QStringLiteral("Show Sidebar"), QStringLiteral("F9"), IconId::PanelLeft, m_split->isFirstVisible(), false, true, false,
       [this]() { toggleSidebar(); }},
      {QStringLiteral("Show Preview"), QStringLiteral("F8"), IconId::PanelRight, m_previewOpen, false, true, false,
       [this]() { togglePreview(); }},
      MenuItem::makeSeparator(),
      {QStringLiteral("Reset Zoom"), QStringLiteral("Ctrl+0"), IconId::Reset, false, false, true, false,
       [this]() { setZoom(1.0); }},
      {QStringLiteral("Keyboard Shortcuts"), QStringLiteral("F1"), IconId::Info, false, false, true, false,
       [this]() { showShortcuts(); }},
      MenuItem::makeSeparator(),
      {QStringLiteral("Close Window"), QStringLiteral("Ctrl+Q"), IconId::X, false, false, true, false,
       [this]() { m_win->close(); }},
  }, 240.0);
}

} // namespace lerp::files
