// Collapsible Preview pane (F8/Space) and Split secondary pane (F3).
#include "FilesApp.hpp"

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <thread>
#include <utility>

using namespace lerp::kit;

namespace lerp::files {

void FilesApp::buildSplitPane(FlexItem* rightSheet) {
  // Optional Secondary Split Pane (F3 / top-right Columns2 icon)
  m_splitPaneSep = new Divider(true);
  m_splitPaneSep->setVisible(false);
  rightSheet->addChild(m_splitPaneSep, 0.0);

  m_splitPaneWrap = new FlexItem(FlexDirection::Column);
  m_splitPaneWrap->setVisibleInLayout(false);
  auto* splitHdr = new FlexItem(FlexDirection::Row);
  splitHdr->setPadding(Tokens::Space::None, Tokens::Space::Md);
  splitHdr->setSpacing(Tokens::Space::Xs + Tokens::Space::Xxs);
  splitHdr->setAlign(FlexAlign::Center);
  splitHdr->setFixedHeight(Tokens::ControlSize::Lg + Tokens::Space::Xxs);
  splitHdr->addChild(makeIconButton(IconId::ArrowUp, [this]() { splitPaneGoUp(); }, Tokens::ControlSize::Sm, 14.0), 0.0);
  m_splitPathLbl = new Label();
  m_splitPathLbl->setFontSize(Tokens::Type::BodySm);
  m_splitPathLbl->setFontWeight(QFont::Medium);
  m_splitPathLbl->setColorRole(ColorRole::Text);
  m_splitPathLbl->setElide(TextElide::Left);
  splitHdr->addChild(m_splitPathLbl, 1.0);
  splitHdr->addChild(makeWindowControlButton(IconId::X, [this]() { toggleSplitPane(); }), 0.0);
  m_splitPaneWrap->addChild(splitHdr, 0.0);
  m_splitPaneWrap->addChild(new Divider(false), 0.0);

  m_splitListView = new VirtualList();
  m_splitListView->setRowHeight(Tokens::ControlSize::RowDefault + Tokens::Space::Xxs);
  m_splitListView->setSpacing(Tokens::Space::Xxs);
  m_splitListView->setRowFactory([this](QQuickItem* p) { return CompactDirRow::create(this, 3, p); });
  m_splitPaneWrap->addChild(m_splitListView, 1.0);
  rightSheet->addChild(m_splitPaneWrap, 0.85);
}

void FilesApp::buildPreviewPane(FlexItem* rightSheet) {
  // Collapsible Right Preview Pane (hidden by default; toggle with F8 / Space)
  m_previewSep = new Divider(true);
  m_previewSep->setVisible(m_previewOpen);
  rightSheet->addChild(m_previewSep, 0.0);

  m_previewPane = new FlexItem(FlexDirection::Column);
  m_previewPane->setFixedWidth(kPreviewPaneW);
  m_previewPane->setPadding(Tokens::Space::Md, Tokens::Space::Md + Tokens::Space::Xxs);
  m_previewPane->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);
  m_previewPane->setVisibleInLayout(m_previewOpen);

  // Header: [Eye] Preview ... (×)
  auto* prevTop = new FlexItem(FlexDirection::Row);
  prevTop->setAlign(FlexAlign::Center);
  prevTop->setSpacing(Tokens::Space::Sm);
  auto* eyeIc = new Icon();
  eyeIc->setIcon(IconId::Eye);
  eyeIc->setSize(15.0);
  eyeIc->setColorRole(ColorRole::TextMuted);
  prevTop->addChild(eyeIc, 0.0);

  auto* prevTitle = new Label();
  prevTitle->setText(QStringLiteral("Preview"));
  prevTitle->setFontSize(Tokens::Type::BodySm);
  prevTitle->setFontWeight(QFont::DemiBold);
  prevTitle->setColorRole(ColorRole::Text);
  prevTop->addChild(prevTitle, 1.0);

  prevTop->addChild(makeWindowControlButton(IconId::X, [this]() { togglePreview(); }), 0.0);
  m_previewPane->addChild(prevTop, 0.0);

  // Empty state: muted prompt when no item is selected
  m_prevEmptyLbl = new Label();
  m_prevEmptyLbl->setText(QStringLiteral("Select an item to preview"));
  m_prevEmptyLbl->setFontSize(Tokens::Type::BodySm);
  m_prevEmptyLbl->setColorRole(ColorRole::TextMuted);
  m_previewPane->addChild(m_prevEmptyLbl, 0.0);

  // Details section: shown ONLY when an item is selected
  m_prevDetailsBox = new FlexItem(FlexDirection::Column);
  m_prevDetailsBox->setSpacing(Tokens::Space::Sm + Tokens::Space::Xxs);
  m_prevDetailsBox->setVisibleInLayout(false);

  auto* prevImgFrame = new FlexItem(FlexDirection::Column);
  prevImgFrame->setBackground(ColorRole::Surface, Tokens::Radius::Xl);
  prevImgFrame->setPadding(Tokens::Space::Md + Tokens::Space::Xxs, Tokens::Space::Md + Tokens::Space::Xxs);
  prevImgFrame->setFixedHeight(176.0);
  prevImgFrame->setAlign(FlexAlign::Center);
  prevImgFrame->setJustify(FlexJustify::Center);
  m_prevImg = new ImageView();
  m_prevImg->setFit(ImageFit::Contain);
  m_prevImg->setFixedSize(148.0, 148.0);
  prevImgFrame->addChild(m_prevImg, 0.0);
  m_prevDetailsBox->addChild(prevImgFrame, 0.0);

  m_prevNameLbl = new Label();
  m_prevNameLbl->setFontSize(Tokens::Type::Body);
  m_prevNameLbl->setFontWeight(QFont::DemiBold);
  m_prevNameLbl->setColorRole(ColorRole::Text);
  m_prevNameLbl->setElide(TextElide::Right);
  m_prevDetailsBox->addChild(m_prevNameLbl, 0.0);

  m_prevTypeLbl = new Label();
  m_prevTypeLbl->setFontSize(Tokens::Type::Label);
  m_prevTypeLbl->setColorRole(ColorRole::TextMuted);
  m_prevDetailsBox->addChild(m_prevTypeLbl, 0.0);

  m_prevDetailsBox->addChild(new Divider(false), 0.0);

  auto addPrevMeta = [this](const QString& key) {
    auto* r = new FlexItem(FlexDirection::Row);
    auto* k = new Label();
    k->setText(key);
    k->setFontSize(Tokens::Type::Label);
    k->setColorRole(ColorRole::TextMuted);
    r->addChild(k, 0.0);
    auto* v = new Label();
    v->setFontSize(Tokens::Type::Label);
    v->setFontWeight(QFont::Medium);
    v->setColorRole(ColorRole::Text);
    v->setTextAlign(TextAlign::End);
    v->setElide(TextElide::Left);
    r->addChild(v, 1.0);
    m_prevDetailsBox->addChild(r, 0.0);
    return v;
  };
  m_prevSizeLbl = addPrevMeta(QStringLiteral("Size"));
  m_prevModLbl = addPrevMeta(QStringLiteral("Modified"));
  m_prevLocLbl = addPrevMeta(QStringLiteral("Location"));

  m_prevTextWrap = new FlexItem(FlexDirection::Column);
  m_prevTextWrap->setBackground(ColorRole::Surface, Tokens::Radius::Md);
  m_prevTextWrap->setPadding(Tokens::Space::Sm, Tokens::Space::Sm + Tokens::Space::Xxs);
  m_prevTextWrap->setVisibleInLayout(false);
  m_prevTextLbl = new Label();
  m_prevTextLbl->setFontSize(Tokens::Type::Caption);
  m_prevTextLbl->setMonospace(true);
  m_prevTextLbl->setColorRole(ColorRole::TextSecondary);
  m_prevTextLbl->setWrap(true);
  m_prevTextLbl->setMaxLines(10);
  m_prevTextLbl->setFixedWidth(226.0);
  m_prevTextWrap->addChild(m_prevTextLbl, 0.0);
  m_prevDetailsBox->addChild(m_prevTextWrap, 0.0);

  m_previewPane->addChild(m_prevDetailsBox, 0.0);

  m_previewPane->addChild(new Spacer(), 1.0);

  // Bottom Action Row: borderless tonal [Open] and [Open With...]
  auto* prevBtns = new FlexItem(FlexDirection::Row);
  prevBtns->setSpacing(Tokens::Space::Sm);
  m_prevOpenBtn = new Button();
  m_prevOpenBtn->setText(QStringLiteral("Open"));
  m_prevOpenBtn->setFontSize(Tokens::Type::BodySm);
  m_prevOpenBtn->setFontWeight(QFont::Medium);
  m_prevOpenBtn->setVariant(ButtonVariant::Subtle);
  m_prevOpenBtn->setRadius(Tokens::Radius::Md);
  m_prevOpenBtn->setControlHeight(Tokens::ControlSize::Lg);
  m_prevOpenBtn->setEnabled(false);
  m_prevOpenBtn->setOnClick([this]() { activateSelected(); });
  prevBtns->addChild(m_prevOpenBtn, 1.0);

  m_prevOpenWithBtn = new Button();
  m_prevOpenWithBtn->setText(QStringLiteral("Open With..."));
  m_prevOpenWithBtn->setFontSize(Tokens::Type::BodySm);
  m_prevOpenWithBtn->setFontWeight(QFont::Normal);
  m_prevOpenWithBtn->setVariant(ButtonVariant::Ghost);
  m_prevOpenWithBtn->setRadius(Tokens::Radius::Md);
  m_prevOpenWithBtn->setControlHeight(Tokens::ControlSize::Lg);
  m_prevOpenWithBtn->setEnabled(false);
  m_prevOpenWithBtn->setOnClick([this]() { openWithMenu(); });
  prevBtns->addChild(m_prevOpenWithBtn, 1.0);
  m_previewPane->addChild(prevBtns, 0.0);
  rightSheet->addChild(m_previewPane, 0.0);
}

// Preview Pane Updates
void FilesApp::updatePreviewPane() {
  const auto* e = findSelectedEntry();
  if (!e) {
    m_async->previewGen.fetch_add(1, std::memory_order_acq_rel);
    m_prevEmptyLbl->setVisibleInLayout(true);
    m_prevDetailsBox->setVisibleInLayout(false);
    m_prevImg->clear();
    m_prevOpenBtn->setEnabled(false);
    m_prevOpenWithBtn->setEnabled(false);
    m_win->relayoutIfDirty(false);
    return;
  }
  updatePreviewPaneForEntry(*e);
}

void FilesApp::updatePreviewPaneForEntry(const lerp::files::FileEntry& e) {
  const std::uint64_t pgen = m_async->previewGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  m_prevEmptyLbl->setVisibleInLayout(false);
  m_prevDetailsBox->setVisibleInLayout(true);
  m_prevOpenBtn->setEnabled(true);
  m_prevOpenWithBtn->setEnabled(true);

  m_prevNameLbl->setText(e.name);
  m_prevTypeLbl->setText(e.typeText);
  m_prevSizeLbl->setText(e.sizeText);
  m_prevModLbl->setText(e.modifiedText);
  m_prevLocLbl->setText(lerp::files::formatFolderTitle(QFileInfo(e.path).absolutePath()));

  QImage img;
  bool needAsyncThumb = false;
  if (e.hasThumb) {
    if (!ThumbnailPool::instance().tryGet(e.path, 220, img)) {
      needAsyncThumb = true;
    }
  }
  if (img.isNull()) img = resolveEntryIcon(e, 128);
  m_prevImg->setImage(img);

  // Async text/code preview snippet in Preview Pane so slow mounts never block UI.
  const QString lowSuf = QFileInfo(e.name).suffix().toLower();
  if (m_prevTextWrap && m_prevTextLbl) {
    m_prevTextLbl->setText(QString());
    m_prevTextWrap->setVisibleInLayout(false);
    if (!e.isDir && !e.isBrokenSymlink && !isTrashDir() && lerp::files::isTextPreviewable(lowSuf, e.mimeType)) {
      auto disp = m_disp;
      auto async = m_async;
      const QString targetPath = e.path;
      std::thread([disp, async, targetPath, pgen]() {
        QString snippet = lerp::files::readTextPreviewSync(targetPath, 1600).trimmed();
        if (snippet.isEmpty()) return;
        UiDispatcher<FilesApp>::post(disp, [disp, async, snippet = std::move(snippet), pgen]() {
          FilesApp* self = disp->owner.data();
          if (!self || async->previewGen.load(std::memory_order_acquire) != pgen) return;
          if (self->m_prevTextLbl && self->m_prevTextWrap) {
            self->m_prevTextLbl->setText(snippet);
            self->m_prevTextWrap->setVisibleInLayout(true);
            self->m_win->relayoutIfDirty(false);
          }
        });
      }).detach();
    }
  }
  m_win->relayoutIfDirty(false);

  if (needAsyncThumb && !ThumbnailPool::instance().isKnownFailed(e.path)) {
    auto async = m_async;
    ThumbnailPool::instance().request(this, e.path, 320, /*priority=*/true, [this, async, pgen](const QImage& decoded) {
      if (!decoded.isNull() && async->previewGen.load(std::memory_order_acquire) == pgen) {
        m_prevImg->setImage(decoded);
      }
    });
  }
}

void FilesApp::togglePreview() {
  m_previewOpen = !m_previewOpen;
  Motion::revealWidth(m_previewPane, m_previewOpen, kPreviewPaneW, m_previewSep, 200);
  savePreferences();
}

// Split Secondary Pane
void FilesApp::toggleSplitPane() {
  m_splitPaneOpen = !m_splitPaneOpen;
  Motion::fadeVisible(m_splitPaneSep, m_splitPaneOpen, 175);
  Motion::fadeVisible(m_splitPaneWrap, m_splitPaneOpen, 185, 0.985);
  if (m_splitPaneOpen && m_splitDir.isEmpty()) {
    const QString start = (m_currentDir.isEmpty() || m_currentDir == recentVirtualPath()) ? QDir::homePath() : m_currentDir;
    loadSplitDir(start);
  } else {
    syncDirectoryWatcher();
  }
  m_win->relayoutIfDirty(true);
}

void FilesApp::splitPaneGoUp() {
  if (m_splitDir.isEmpty() || m_splitDir == QStringLiteral("/")) return;
  QDir d(m_splitDir);
  if (d.cdUp()) loadSplitDir(d.absolutePath());
}

void FilesApp::loadSplitDir(const QString& dir) {
  m_splitDir = QDir::cleanPath(dir);
  m_splitPathLbl->setText(lerp::files::formatFolderTitle(m_splitDir));
  syncDirectoryWatcher();
  const bool showHidden = m_showHidden;
  const std::uint64_t gen = m_async->splitScanGen.fetch_add(1, std::memory_order_acq_rel) + 1;

  auto disp = m_disp;
  auto async = m_async;
  std::thread([disp, async, dir = m_splitDir, showHidden, gen]() {
    QVector<lerp::files::FileEntry> entries = lerp::files::scanDirectorySync(dir, showHidden, false, nullptr);
    std::sort(entries.begin(), entries.end(), [](const lerp::files::FileEntry& a, const lerp::files::FileEntry& b) {
      if (a.isDir != b.isDir) return a.isDir;
      return naturalCompare(a.name, b.name) < 0;
    });
    UiDispatcher<FilesApp>::post(disp, [disp, async, entries = std::move(entries), gen]() mutable {
      FilesApp* self = disp->owner.data();
      if (!self || async->splitScanGen.load(std::memory_order_acquire) != gen) return;
      self->m_splitEntries = std::move(entries);
      self->m_splitListView->setCount(static_cast<int>(self->m_splitEntries.size()));
    });
  }).detach();
}

void FilesApp::openDirInSplitPane(const QString& dir) {
  if (isVirtualDir(dir) || !QFileInfo(dir).isDir()) return;
  if (!m_splitPaneOpen) toggleSplitPane();
  loadSplitDir(dir);
}

} // namespace lerp::files
