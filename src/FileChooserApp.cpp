// Pure C++23 XDG FileChooser v4 dialog on liblerpkit.
// Reuses FileTypes + GioHelpers + IconThemeCache + VolumeHelpers + ThumbnailPool.
// Supports OpenFile (single/multi/directory), SaveFile (overwrite confirmation), SaveFiles,
// XDG filters (glob & MIME), XDG choices (dropdowns & checkboxes), Grid/List views,
// inline search, editable Ctrl+L path bar, New Folder modal, and F8 Preview pane.
#include "FileChooserApp.hpp"
#include "lerp/kit/AppEntry.hpp"

#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QMouseEvent>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <thread>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

namespace {

QRegularExpression globToRegex(const QString& glob) {
  const QString rx = QRegularExpression::wildcardToRegularExpression(glob);
  return QRegularExpression(rx, QRegularExpression::CaseInsensitiveOption);
}

ChooserSpec parseSpec(int argc, char* argv[]) {
  ChooserSpec spec;
  QString rawJson;
  for (int i = 1; i < argc; ++i) {
    if (!argv[i]) continue;
    const QString a = QString::fromUtf8(argv[i]);
    if (a == QLatin1String("--spec") && i + 1 < argc && argv[i + 1]) {
      rawJson = QString::fromUtf8(argv[++i]);
    } else if (a.startsWith(QLatin1Char('{'))) {
      rawJson = a;
    } else if (!a.startsWith(QLatin1Char('-')) && spec.currentFolder.isEmpty() && QFileInfo(a).isDir()) {
      spec.currentFolder = a;
    }
  }

  if (!rawJson.isEmpty()) {
    const QJsonDocument doc = QJsonDocument::fromJson(rawJson.toUtf8());
    if (doc.isObject()) {
      const QJsonObject o = doc.object();
      spec.mode = o.value(QStringLiteral("mode")).toString(QStringLiteral("open"));
      spec.title = o.value(QStringLiteral("title")).toString();
      spec.acceptLabel = o.value(QStringLiteral("accept_label")).toString();
      spec.multiple = o.value(QStringLiteral("multiple")).toBool(false);
      spec.directory = o.value(QStringLiteral("directory")).toBool(false);
      spec.currentFolder = o.value(QStringLiteral("current_folder")).toString();
      spec.currentName = o.value(QStringLiteral("current_name")).toString();
      for (const QJsonValue& fv : o.value(QStringLiteral("files")).toArray()) {
        const QString s = fv.toString();
        if (!s.isEmpty()) spec.saveFiles.append(s);
      }

      for (const QJsonValue& fVal : o.value(QStringLiteral("filters")).toArray()) {
        const QJsonObject fo = fVal.toObject();
        FileFilter ff;
        ff.name = fo.value(QStringLiteral("name")).toString();
        for (const QJsonValue& pVal : fo.value(QStringLiteral("patterns")).toArray()) {
          const QJsonObject po = pVal.toObject();
          FilterRule r;
          r.type = po.value(QStringLiteral("type")).toInt(0);
          r.pattern = po.value(QStringLiteral("value")).toString();
          r.regex = globToRegex(r.pattern);
          if (!r.pattern.isEmpty()) ff.rules.push_back(std::move(r));
        }
        if (!ff.name.isEmpty() || !ff.rules.empty()) {
          if (ff.name.isEmpty()) ff.name = QStringLiteral("Custom Filter");
          spec.filters.push_back(std::move(ff));
        }
      }
      if (!spec.filters.empty()) {
        spec.currentFilterIndex = std::clamp(
            o.value(QStringLiteral("current_filter_index")).toInt(0),
            0, static_cast<int>(spec.filters.size()) - 1);
      }

      for (const QJsonValue& cVal : o.value(QStringLiteral("choices")).toArray()) {
        const QJsonObject co = cVal.toObject();
        PortalChoice ch;
        ch.id = co.value(QStringLiteral("id")).toString();
        ch.label = co.value(QStringLiteral("label")).toString(ch.id);
        ch.value = co.value(QStringLiteral("initial")).toString();
        for (const QJsonValue& oVal : co.value(QStringLiteral("options")).toArray()) {
          const QJsonObject oo = oVal.toObject();
          const QString oid = oo.value(QStringLiteral("id")).toString();
          const QString olabel = oo.value(QStringLiteral("label")).toString(oid);
          if (!oid.isEmpty()) ch.options.push_back(ChoiceOption{oid, olabel});
        }
        if (ch.options.empty() && ch.value.isEmpty()) ch.value = QStringLiteral("false");
        else if (!ch.options.empty() && ch.value.isEmpty()) ch.value = ch.options.front().id;
        if (!ch.id.isEmpty()) spec.choices.push_back(std::move(ch));
      }
    }
  }

  if (spec.title.isEmpty()) {
    if (spec.mode == QLatin1String("save")) spec.title = QStringLiteral("Save File");
    else if (spec.mode == QLatin1String("save-files")) spec.title = QStringLiteral("Save Files");
    else if (spec.directory) spec.title = spec.multiple ? QStringLiteral("Select Folders") : QStringLiteral("Select Folder");
    else spec.title = spec.multiple ? QStringLiteral("Open Files") : QStringLiteral("Open File");
  }
  if (spec.acceptLabel.isEmpty()) {
    if (spec.mode == QLatin1String("save") || spec.mode == QLatin1String("save-files")) {
      spec.acceptLabel = QStringLiteral("Save");
    } else if (spec.directory) {
      spec.acceptLabel = QStringLiteral("Select");
    } else {
      spec.acceptLabel = QStringLiteral("Open");
    }
  }
  if (spec.currentFolder.isEmpty() || !QFileInfo(spec.currentFolder).isDir()) {
    spec.currentFolder = QDir::homePath();
  }
  return spec;
}

} // namespace

FileChooserApp::FileChooserApp(int argc, char* argv[], bool pluginMode)
    : m_pluginMode(pluginMode)
    , m_spec(parseSpec(argc, argv))
    , m_disp(std::make_shared<UiDispatcher<FileChooserApp>>(this)) {
  m_activeFilterIdx = m_spec.currentFilterIndex;

  WindowConfig cfg;
  cfg.title = m_spec.title;
  cfg.appId = QStringLiteral("org.lerp.FileChooser");
  cfg.width = 940;
  cfg.height = 620;
  cfg.minWidth = 680;
  cfg.minHeight = 460;
  cfg.showHeader = false;
  cfg.showMinimize = false;
  cfg.frameBgRole = ColorRole::Transparent;
  m_win = new Window(cfg);
  if (m_pluginMode) setParent(m_win);
  m_win->installEventFilter(this);

  connect(&Theme::instance(), &Theme::changed, this, [this]() {
    IconThemeCache::instance().reloadIfThemeChanged();
    refreshViews();
    updatePreview();
  });

  buildBody();
  installShortcuts();

  m_thumbScheduler.init(this, [this]() {
    refreshViews();
    if (m_previewOpen) updatePreview();
  });

  m_dirSession = std::make_unique<luciole::DirectorySession>();
  m_dirSession->setChangedCallback([this]() {
    if (!m_dirSession) return;
    const auto& snap = m_dirSession->snapshot();
    if (snap.status != luciole::DirectoryStatus::Ready && !snap.incrementalResults) return;
    if (m_snapTracker.isMetadataOnlyUpdate(snap)) {
      m_snapTracker.metadataLoading = snap.metadataLoading;
      return;
    }
    m_snapTracker.metadataLoading = snap.metadataLoading;
    scheduleDirectoryProjection(snap);
  });

  navigateTo(m_spec.currentFolder, true);
  m_volTimer = new QTimer(this);
  m_volTimer->setSingleShot(true);
  m_volTimer->setInterval(120);
  connect(m_volTimer, &QTimer::timeout, this, [this]() { refreshDrivesAsync(); });
  m_volWatcher = std::make_unique<VolumeWatcher>([this]() {
    if (m_volTimer) m_volTimer->start();
  });
  refreshDrivesAsync();
  m_win->relayoutIfDirty(true);
  if (m_spec.mode == QLatin1String("save") && m_saveNameField) {
    focusSaveFilenameStem();
  }
}

FileChooserApp::~FileChooserApp() {
  if (m_dirSession) {
    m_dirSession->setChangedCallback({});
    m_dirSession->cancel();
  }
  m_thumbScheduler.reset();
  m_disp->shutdown();
  m_volWatcher.reset();
  m_scanGen.fetch_add(1, std::memory_order_release);
  m_projectionGen.fetch_add(1, std::memory_order_release);
  m_previewGen.fetch_add(1, std::memory_order_release);
  if (!m_pluginMode) {
    delete m_win;
    m_win = nullptr;
  }
}

bool FileChooserApp::eventFilter(QObject* watched, QEvent* ev) {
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

void FileChooserApp::installShortcuts() {
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+L")), [this]() { togglePathEdit(true); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+F")), [this]() {
    toggleSearch(true);
    m_searchField->selectAll();
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+H")), [this]() {
    m_showHidden = !m_showHidden;
    reloadCurrentDir();
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+1")), [this]() {
    m_viewSeg->setSelectedIndex(0);
    setViewMode(ViewMode::List);
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+2")), [this]() {
    m_viewSeg->setSelectedIndex(1);
    setViewMode(ViewMode::Grid);
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+N")), [this]() { showNewFolderDialog(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Left")), [this]() { goBack(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Right")), [this]() { goForward(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Up")), [this]() { goUp(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Home")), [this]() { navigateTo(QDir::homePath(), true); });
  m_win->addShortcut(QKeySequence(Qt::Key_F5), [this]() { reloadCurrentDir(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+R")), [this]() { reloadCurrentDir(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F8), [this]() { togglePreviewPane(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+E")), [this]() { focusSaveFilenameStem(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+N")), [this]() { focusSaveFilenameStem(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+A")), [this]() {
    if (!m_spec.multiple) return;
    m_selected.clear();
    for (const auto& e : m_filtered) {
      if (m_spec.directory ? e.isDir : !e.isDir) m_selected.insert(e.path.toStdString());
    }
    refreshViews();
    syncAcceptState();
  });
  m_win->addShortcut(QKeySequence(Qt::Key_Escape), [this]() {
    if (m_pathEditMode) {
      togglePathEdit(false);
    } else if (m_searchOpen) {
      closeSearchPreservingSelection();
    } else {
      m_win->close();
    }
  });
  m_win->setKeyHandler([this](int key, Qt::KeyboardModifiers mods, const QString& text) -> bool {
    return handleViewKeyPress(key, mods, text);
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl++")), [this]() { setZoom(m_zoom + 0.15); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+=")), [this]() { setZoom(m_zoom + 0.15); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+-")), [this]() { setZoom(m_zoom - 0.15); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+0")), [this]() { setZoom(1.0); });
  m_win->setWheelHandler([this](const QPoint& angleDelta, Qt::KeyboardModifiers mods, const QPointF&) -> bool {
    if (!(mods & Qt::ControlModifier)) return false;
    const int dy = angleDelta.y();
    if (dy == 0) return false;
    m_wheelZoomAccum += dy;
    constexpr int kStep = 120;
    if (std::abs(m_wheelZoomAccum) >= kStep) {
      const int steps = m_wheelZoomAccum / kStep;
      m_wheelZoomAccum %= kStep;
      setZoom(m_zoom + 0.15 * static_cast<double>(steps));
    }
    return true;
  });
}

void FileChooserApp::focusSaveFilenameStem() {
  if (!m_saveNameField) return;
  m_saveNameField->focusInput();
  const QString name = m_saveNameField->text();
  m_saveNameField->selectRange(0, filenameExtensionOffset(name));
}

void FileChooserApp::setSingleSelection(int idx, bool scroll, bool manual) {
  if (idx < 0 || idx >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_filtered[static_cast<std::size_t>(idx)];
  m_selected.clear();
  m_selected.insert(e.path.toStdString());
  m_cursorIdx = idx;
  m_anchorIdx = idx;
  if (manual && m_spec.mode == QLatin1String("save") && !e.isDir && m_saveNameField) {
    m_saveNameField->setText(e.name);
  }
  if (scroll) scrollCursorIntoView(idx);
  refreshViews();
  syncAcceptState();
  updatePreview();
}

void FileChooserApp::selectRangeTo(int idx, bool scroll) {
  if (m_filtered.empty()) return;
  idx = std::clamp(idx, 0, static_cast<int>(m_filtered.size()) - 1);
  if (!m_spec.multiple) {
    setSingleSelection(idx, scroll, true);
    return;
  }
  const int anchor = (m_anchorIdx >= 0 && m_anchorIdx < static_cast<int>(m_filtered.size())) ? m_anchorIdx : idx;
  const int lo = std::min(anchor, idx);
  const int hi = std::max(anchor, idx);
  m_selected.clear();
  for (int i = lo; i <= hi; ++i) {
    m_selected.insert(m_filtered[static_cast<std::size_t>(i)].path.toStdString());
  }
  m_cursorIdx = idx;
  m_anchorIdx = anchor;
  if (scroll) scrollCursorIntoView(idx);
  refreshViews();
  syncAcceptState();
  updatePreview();
}

void FileChooserApp::selectByPath(const QString& path, bool scroll, bool manual) {
  for (int i = 0; i < static_cast<int>(m_filtered.size()); ++i) {
    if (m_filtered[static_cast<std::size_t>(i)].path == path) {
      setSingleSelection(i, scroll, manual);
      return;
    }
  }
}

void FileChooserApp::closeSearchPreservingSelection() {
  QString keep;
  if (!m_selected.empty()) keep = QString::fromStdString(*m_selected.begin());
  m_searchField->clearFocus();
  toggleSearch(false);
  if (!keep.isEmpty()) selectByPath(keep, true, /*manual=*/false);
}

bool FileChooserApp::handleViewKeyPress(int key, Qt::KeyboardModifiers mods, const QString& text) {
  const int cnt = static_cast<int>(m_filtered.size());

  if (key == Qt::Key_Backspace) {
    goUp();
    return true;
  }
  if (key == Qt::Key_Space && (mods & Qt::ControlModifier) && m_spec.multiple) {
    if (m_cursorIdx >= 0 && m_cursorIdx < cnt) {
      const std::string k = m_filtered[static_cast<std::size_t>(m_cursorIdx)].path.toStdString();
      if (m_selected.count(k)) m_selected.erase(k);
      else m_selected.insert(k);
      refreshViews();
      syncAcceptState();
      return true;
    }
  } else if (key == Qt::Key_Space && mods == Qt::NoModifier) {
    togglePreviewPane();
    return true;
  }

  if ((mods == Qt::NoModifier || mods == Qt::ShiftModifier) && (text == QLatin1String("/") || text == QLatin1String("~"))) {
    togglePathEdit(true, text == QLatin1String("~") ? QStringLiteral("~/") : QStringLiteral("/"), false);
    return true;
  }

  if (key == Qt::Key_Return || key == Qt::Key_Enter) {
    if (m_selected.size() == 1) {
      const std::string only = *m_selected.begin();
      for (int i = 0; i < cnt; ++i) {
        if (m_filtered[static_cast<std::size_t>(i)].path.toStdString() == only &&
            m_filtered[static_cast<std::size_t>(i)].isDir) {
          navigateTo(m_filtered[static_cast<std::size_t>(i)].path, true);
          return true;
        }
      }
    }
    acceptSelection();
    return true;
  }

  const bool shift = (mods & Qt::ShiftModifier) != 0;
  const bool alt = (mods & Qt::AltModifier) != 0;
  if (!alt && cnt > 0) {
    int next = m_cursorIdx;
    bool navKey = false;
    const int cols = (m_viewMode == ViewMode::Grid) ? std::max(1, m_gridView->columns()) : 1;
    const int pageRows = (m_viewMode == ViewMode::Grid) ? m_gridView->visibleRows() : m_listView->visibleRows();

    if (key == Qt::Key_Down) { navKey = true; next = (m_cursorIdx < 0) ? 0 : std::min(cnt - 1, m_cursorIdx + cols); }
    else if (key == Qt::Key_Up) { navKey = true; next = (m_cursorIdx < 0) ? cnt - 1 : std::max(0, m_cursorIdx - cols); }
    else if (key == Qt::Key_Right && m_viewMode == ViewMode::Grid) { navKey = true; next = (m_cursorIdx < 0) ? 0 : std::min(cnt - 1, m_cursorIdx + 1); }
    else if (key == Qt::Key_Left && m_viewMode == ViewMode::Grid) { navKey = true; next = (m_cursorIdx < 0) ? 0 : std::max(0, m_cursorIdx - 1); }
    else if (key == Qt::Key_Home) { navKey = true; next = 0; }
    else if (key == Qt::Key_End) { navKey = true; next = cnt - 1; }
    else if (key == Qt::Key_PageDown) { navKey = true; next = (m_cursorIdx < 0) ? 0 : std::min(cnt - 1, m_cursorIdx + std::max(1, pageRows) * cols); }
    else if (key == Qt::Key_PageUp) { navKey = true; next = (m_cursorIdx < 0) ? 0 : std::max(0, m_cursorIdx - std::max(1, pageRows) * cols); }

    if (navKey) {
      if (shift) selectRangeTo(next, true);
      else setSingleSelection(next, true, /*manual=*/true);
      return true;
    }
  }

  // Type-to-search inside FileChooser
  if ((mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == 0 && !text.isEmpty()) {
    const QChar ch = text.at(0);
    if (ch.isPrint() && !ch.isSpace()) {
      if (!m_searchOpen) toggleSearch(true);
      const QString nextQ = m_searchField->text() + text;
      m_searchField->setText(nextQ);
      m_searchField->focusInput();
      m_searchField->setCursorPosition(static_cast<int>(nextQ.size()));
      return true;
    }
  }
  return false;
}

void FileChooserApp::openChoicesPopover(Button* anchorBtn) {
  constexpr qreal kPopW = 310.0;
  auto* pop = new FlexItem(FlexDirection::Column);
  pop->setBackground(ColorRole::PopoverBg, Tokens::Radius::Card);
  pop->setPadding(Tokens::Space::Md, Tokens::Space::Md);
  pop->setSpacing(Tokens::Space::Sm);
  pop->setFixedWidth(kPopW);

  auto* grp = new PreferencesGroup();
  grp->setTitle(QStringLiteral("Options"));
  for (std::size_t i = 0; i < m_spec.choices.size(); ++i) {
    const auto& ch = m_spec.choices[i];
    if (ch.options.empty()) {
      auto* row = new CheckRow();
      row->setTitle(ch.label);
      row->setChecked(ch.value == QLatin1String("true"));
      row->setOnToggled([this, i](bool on) {
        m_spec.choices[i].value = on ? QStringLiteral("true") : QStringLiteral("false");
      });
      grp->addRow(row);
    } else {
      std::vector<QString> labels;
      int curIdx = 0;
      for (int k = 0; k < static_cast<int>(ch.options.size()); ++k) {
        labels.push_back(ch.options[static_cast<std::size_t>(k)].label);
        if (ch.options[static_cast<std::size_t>(k)].id == ch.value) curIdx = k;
      }
      auto* row = new ComboRow();
      row->setTitle(ch.label);
      row->setOptions(labels);
      row->setSelectedIndex(curIdx);
      row->setComboWidth(148.0);
      row->setOnChanged([this, i](int k) {
        if (k >= 0 && k < static_cast<int>(m_spec.choices[i].options.size())) {
          m_spec.choices[i].value = m_spec.choices[i].options[static_cast<std::size_t>(k)].id;
        }
      });
      grp->addRow(row);
    }
  }
  pop->addChild(grp, 0.0);

  pop->relayout(true);
  const qreal popH = std::max<qreal>(80.0, pop->implicitHeight());
  const QPointF anchor = anchorBtn->mapToScene(QPointF(0.0, 0.0));
  const qreal clampedX = std::clamp(anchor.x(), Tokens::Space::Md,
                                    std::max<qreal>(Tokens::Space::Md, m_win->width() - kPopW - Tokens::Space::Md));
  const qreal preferredY = anchor.y() - popH - Tokens::Space::Sm;
  const qreal clampedY = std::clamp(preferredY, Tokens::Space::Md,
                                    std::max<qreal>(Tokens::Space::Md, m_win->height() - popH - Tokens::Space::Md));
  m_win->showOverlay(pop, QPointF(clampedX, clampedY), false);
}

void FileChooserApp::showNewFolderDialog() {
  InputDialogSpec spec;
  spec.title = QStringLiteral("New Folder");
  spec.placeholder = QStringLiteral("Folder name");
  spec.confirmLabel = QStringLiteral("Create");
  spec.width = 340.0;
  spec.validate = [this](const QString& raw) -> QString {
    const QString name = raw.trimmed();
    if (name.isEmpty() || name.contains(QLatin1Char('/'))) return QStringLiteral("Enter a valid folder name.");
    if (QFileInfo::exists(QDir(m_currentDir).filePath(name))) return QStringLiteral("A folder with this name already exists.");
    return {};
  };
  spec.onAccept = [this](const QString& raw) {
    const QString name = raw.trimmed();
    QDir d(m_currentDir);
    if (d.mkdir(name)) navigateTo(d.filePath(name), true);
  };
  showInputDialog(m_win, spec);
}

void FileChooserApp::showOverwriteConfirm(const QString& targetPath) {
  ConfirmDialogSpec spec;
  spec.title = QStringLiteral("Replace Existing File?");
  spec.message = QStringLiteral("A file named \"%1\" already exists in this folder. Replacing it will overwrite its contents.")
                     .arg(QFileInfo(targetPath).fileName());
  spec.confirmLabel = QStringLiteral("Replace");
  spec.danger = true;
  spec.width = 360.0;
  spec.onConfirm = [this, targetPath]() { finishWithPaths({targetPath}); };
  spec.onCancel = [this]() { focusSaveFilenameStem(); };
  showConfirmDialog(m_win, spec);
}

void FileChooserApp::navigateTo(const QString& dirPath, bool pushHistory) {
  const QFileInfo fi(dirPath);
  const QString clean = fi.isDir() ? QDir::cleanPath(fi.absoluteFilePath()) : QDir::homePath();
  if (pushHistory) {
    if (m_histPos >= 0 && m_histPos + 1 < static_cast<int>(m_history.size())) {
      m_history.resize(static_cast<std::size_t>(m_histPos + 1));
    }
    if (m_history.empty() || m_history.back() != clean) {
      m_history.push_back(clean);
      m_histPos = static_cast<int>(m_history.size()) - 1;
    }
  }
  if (m_searchOpen || !m_searchQuery.isEmpty()) {
    m_searchOpen = false;
    m_searchField->setVisible(false);
    m_searchField->clear();
    m_searchField->setMatchCount(0, 0);
    m_searchQuery.clear();
  }
  m_currentDir = clean;
  m_selected.clear();
  m_cursorIdx = -1;
  m_anchorIdx = -1;
  m_backBtn->setEnabled(m_histPos > 0);
  m_fwdBtn->setEnabled(m_histPos >= 0 && m_histPos + 1 < static_cast<int>(m_history.size()));
  m_upBtn->setEnabled(m_currentDir != QLatin1String("/"));
  rebuildBreadcrumbs();
  if (m_sidebar) m_sidebar->setSelectedId(clean, false);
  reloadCurrentDir();
}

void FileChooserApp::goBack() {
  if (m_histPos > 0) navigateTo(m_history[static_cast<std::size_t>(--m_histPos)], false);
}

void FileChooserApp::goForward() {
  if (m_histPos >= 0 && m_histPos + 1 < static_cast<int>(m_history.size())) {
    navigateTo(m_history[static_cast<std::size_t>(++m_histPos)], false);
  }
}

void FileChooserApp::goUp() {
  if (m_currentDir == QLatin1String("/")) return;
  const QString exited = m_currentDir;
  QDir d(m_currentDir);
  if (d.cdUp()) {
    m_pendingSelectPath = exited;
    navigateTo(d.absolutePath(), true);
  }
}

void FileChooserApp::reloadCurrentDir() {
  m_scanGen.fetch_add(1, std::memory_order_acq_rel);
  m_projectionGen.fetch_add(1, std::memory_order_acq_rel);
  m_thumbScheduler.reset();
  m_snapTracker.reset();
  if (m_dirSession) {
    m_dirSession->open(FileEngine::locationFromPathOrUri(m_currentDir));
  }
}

void FileChooserApp::scheduleDirectoryProjection(const luciole::DirectorySnapshot& snap) {
  const std::uint64_t projGen = m_projectionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  const bool showHidden = m_showHidden;
  const bool isReady = (snap.status == luciole::DirectoryStatus::Ready);
  const std::uint64_t snapGen = snap.generation;
  const std::size_t snapCount = snap.entries.size();

  auto commit = [this, isReady, snapGen, snapCount](QVector<FileEntry> converted) {
    m_snapTracker.record(snapGen, isReady, snapCount, false);
    m_allEntries = std::move(converted);
    applyFilterAndSort();
    if (isReady && !m_pendingSelectPath.isEmpty()) {
      const QString want = std::exchange(m_pendingSelectPath, {});
      selectByPath(want, true, /*manual=*/false);
    }
  };

  if (snapCount <= 512) {
    commit(FileEngine::toFileEntries(snap.entries, showHidden));
    return;
  }

  luciole::DirectoryEntries immutableEntries = snap.entries;
  auto disp = m_disp;
  std::thread([disp, immutableEntries = std::move(immutableEntries), showHidden, isReady, snapGen, snapCount, projGen]() mutable {
    if (!disp->alive.load(std::memory_order_acquire)) return;
    QVector<FileEntry> converted = FileEngine::toFileEntries(immutableEntries, showHidden);
    UiDispatcher<FileChooserApp>::post(
        disp,
        [disp, converted = std::move(converted), isReady, snapGen, snapCount, projGen]() mutable {
          FileChooserApp* self = disp->owner.data();
          if (!self || self->m_projectionGen.load(std::memory_order_acquire) != projGen) return;
          self->m_snapTracker.record(snapGen, isReady, snapCount, false);
          self->m_allEntries = std::move(converted);
          self->applyFilterAndSort();
          if (isReady && !self->m_pendingSelectPath.isEmpty()) {
            const QString want = std::exchange(self->m_pendingSelectPath, {});
            self->selectByPath(want, true, /*manual=*/false);
          }
        });
  }).detach();
}

bool FileChooserApp::matchesActiveFilter(const lerp::files::FileEntry& e) const {
  if (e.isDir) return true;
  if (m_spec.directory) return false;
  if (m_showAllOverride || m_spec.filters.empty() || m_activeFilterIdx < 0 ||
      m_activeFilterIdx >= static_cast<int>(m_spec.filters.size())) {
    return true;
  }
  const auto& filter = m_spec.filters[static_cast<std::size_t>(m_activeFilterIdx)];
  if (filter.rules.empty()) return true;

  for (const auto& rule : filter.rules) {
    if (rule.type == 0) {
      if (rule.pattern == QLatin1String("*") || rule.pattern == QLatin1String("*.*")) return true;
      if (rule.regex.match(e.name).hasMatch()) return true;
    } else {
      if (rule.pattern == QLatin1String("*/*") || rule.pattern == QLatin1String("application/octet-stream")) return true;
      if (!e.mimeType.isEmpty() && rule.regex.match(e.mimeType).hasMatch()) return true;
    }
  }
  return false;
}

void FileChooserApp::applyFilteredEntries(std::vector<lerp::files::FileEntry> filtered) {
  m_filtered = std::move(filtered);

  const int cnt = static_cast<int>(m_filtered.size());
  if (cnt == 0) {
    m_cursorIdx = -1;
    m_anchorIdx = -1;
  } else {
    if (m_cursorIdx >= cnt) m_cursorIdx = cnt - 1;
    if (m_anchorIdx >= cnt) m_anchorIdx = cnt - 1;
  }

  if (m_searchField) {
    if (m_searchQuery.isEmpty()) m_searchField->setMatchCount(0, 0);
    else m_searchField->setMatchCount(cnt > 0 ? std::max(1, m_cursorIdx + 1) : 0, cnt);
  }

  updateViewportVisibility();
  m_listView->setCount(cnt);
  m_gridView->setCount(cnt);
  syncAcceptState();
  updatePreview();
}

void FileChooserApp::applyFilterAndSort() {
  QVector<lerp::files::FileEntry> matched;
  matched.reserve(m_allEntries.size());
  const QString q = m_searchQuery;

  for (const auto& e : m_allEntries) {
    if (!q.isEmpty() && !e.name.contains(q, Qt::CaseInsensitive)) continue;
    if (!matchesActiveFilter(e)) continue;
    matched.append(e);
  }

  const std::vector<int> order = computeFilteredSortedIndices(
      matched, QString(), m_sortKey, m_sortAsc, m_foldersFirst, false);

  std::vector<lerp::files::FileEntry> sorted;
  sorted.reserve(order.size());
  for (int idx : order) {
    sorted.push_back(std::move(matched[idx]));
  }
  applyFilteredEntries(std::move(sorted));
}

void FileChooserApp::onItemClicked(int index, Qt::KeyboardModifiers mods) {
  if (index < 0 || index >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_filtered[static_cast<std::size_t>(index)];
  const std::string key = e.path.toStdString();

  if (m_spec.multiple && (mods & Qt::ShiftModifier)) {
    selectRangeTo(index, false);
    return;
  }
  if (m_spec.multiple && (mods & Qt::ControlModifier)) {
    if (m_selected.count(key)) m_selected.erase(key);
    else m_selected.insert(key);
    m_cursorIdx = index;
    if (m_anchorIdx < 0) m_anchorIdx = index;
  } else {
    m_selected.clear();
    m_selected.insert(key);
    m_cursorIdx = index;
    m_anchorIdx = index;
  }

  if (m_spec.mode == QLatin1String("save") && !e.isDir && m_saveNameField) {
    m_saveNameField->setText(e.name);
  }
  refreshViews();
  syncAcceptState();
  updatePreview();
}

void FileChooserApp::onItemDoubleClicked(int index) {
  if (index < 0 || index >= static_cast<int>(m_filtered.size())) return;
  const auto& e = m_filtered[static_cast<std::size_t>(index)];
  if (e.isDir) {
    navigateTo(e.path, true);
    return;
  }
  m_selected.clear();
  m_selected.insert(e.path.toStdString());
  if (m_spec.mode == QLatin1String("save") && m_saveNameField) {
    m_saveNameField->setText(e.name);
  }
  acceptSelection();
}

void FileChooserApp::syncAcceptState() {
  auto sortTxt = [this](const char* base, SortKey k) {
    if (m_sortKey != k) return QString::fromUtf8(base);
    return (m_sortAsc ? QStringLiteral("↑ ") : QStringLiteral("↓ ")) + QString::fromUtf8(base);
  };
  if (m_hdrNameLbl) m_hdrNameLbl->setText(sortTxt("Name", SortKey::Name));
  if (m_hdrTypeLbl) m_hdrTypeLbl->setText(sortTxt("Type", SortKey::Type));
  if (m_hdrSizeLbl) m_hdrSizeLbl->setText(sortTxt("Size", SortKey::Size));
  if (m_hdrModLbl) m_hdrModLbl->setText(sortTxt("Modified", SortKey::Modified));

  if (m_spec.mode == QLatin1String("save")) {
    const QString typed = m_saveNameField ? m_saveNameField->text().trimmed() : QString();
    const bool ok = !typed.isEmpty();
    m_acceptBtn->setEnabled(ok);
    const QString candidate = ok ? QDir(m_currentDir).filePath(typed) : QString();
    const bool willOverwrite = ok && QFileInfo::exists(candidate) && !QFileInfo(candidate).isDir();
    m_acceptBtn->setText(willOverwrite ? QStringLiteral("Replace") : m_spec.acceptLabel);
    m_acceptBtn->setVariant(willOverwrite ? ButtonVariant::Danger : ButtonVariant::Primary);
    if (m_restoreNameBtn) {
      m_restoreNameBtn->setVisibleInLayout(!m_spec.currentName.isEmpty() && typed != m_spec.currentName);
    }
    m_statusLbl->setText(willOverwrite ? QStringLiteral("Will replace existing file")
                                       : QStringLiteral("%1 items").arg(m_filtered.size()));
  } else if (m_spec.mode == QLatin1String("save-files") || m_spec.directory) {
    m_acceptBtn->setEnabled(true);
    m_statusLbl->setText(m_selected.empty()
                             ? QStringLiteral("Current folder: %1").arg(QFileInfo(m_currentDir).fileName())
                             : QStringLiteral("%1 selected").arg(m_selected.size()));
  } else {
    int validFiles = 0;
    for (const auto& e : m_filtered) {
      if (!e.isDir && m_selected.count(e.path.toStdString()) > 0) ++validFiles;
    }
    m_acceptBtn->setEnabled(validFiles > 0);
    m_statusLbl->setText(validFiles > 0 ? QStringLiteral("%1 selected").arg(validFiles)
                                        : QStringLiteral("%1 items").arg(m_filtered.size()));
  }
}

void FileChooserApp::acceptSelection() {
  if (m_spec.mode == QLatin1String("save")) {
    if (!m_saveNameField) return;
    const QString name = m_saveNameField->text().trimmed();
    if (name.isEmpty()) return;
    const QString target = QDir(m_currentDir).filePath(name);
    if (QFileInfo::exists(target) && !QFileInfo(target).isDir()) {
      showOverwriteConfirm(target);
      return;
    }
    finishWithPaths({target});
    return;
  }

  if (m_spec.mode == QLatin1String("save-files")) {
    QStringList out;
    const QDir dir(m_currentDir);
    for (const QString& fn : m_spec.saveFiles) {
      out.append(dir.filePath(QFileInfo(fn).fileName()));
    }
    if (out.isEmpty()) out.append(m_currentDir);
    finishWithPaths(out);
    return;
  }

  if (m_spec.directory) {
    QStringList dirs;
    for (const auto& e : m_filtered) {
      if (e.isDir && m_selected.count(e.path.toStdString()) > 0) dirs.append(e.path);
    }
    if (dirs.isEmpty()) dirs.append(m_currentDir);
    finishWithPaths(dirs);
    return;
  }

  QStringList files;
  for (const auto& e : m_filtered) {
    if (!e.isDir && m_selected.count(e.path.toStdString()) > 0) files.append(e.path);
  }
  if (files.isEmpty()) return;
  finishWithPaths(files);
}

void FileChooserApp::finishWithPaths(const QStringList& paths) {
  QJsonObject res;
  res.insert(QStringLiteral("accepted"), true);
  QJsonArray uris;
  for (const QString& p : paths) {
    uris.append(QUrl::fromLocalFile(p).toString(QUrl::FullyEncoded));
  }
  res.insert(QStringLiteral("uris"), uris);
  if (!m_showAllOverride && m_activeFilterIdx >= 0 && m_activeFilterIdx < static_cast<int>(m_spec.filters.size())) {
    res.insert(QStringLiteral("current_filter_index"), m_activeFilterIdx);
  }
  if (!m_spec.choices.empty()) {
    QJsonObject chObj;
    for (const auto& ch : m_spec.choices) {
      chObj.insert(ch.id, ch.value);
    }
    res.insert(QStringLiteral("choices"), chObj);
  }
  m_win->finishModal(QString::fromUtf8(QJsonDocument(res).toJson(QJsonDocument::Compact)));
}

} // namespace lerp::files

LERPKIT_APP_ENTRY("chooser", "org.lerp.FileChooser", "Select File", lerp::files::FileChooserApp)
