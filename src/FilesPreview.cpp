// Collapsible Preview pane (F8/Space) and Split secondary pane (F3).
#include "FilesApp.hpp"
#include "lerp/kit/UI.hpp"

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <thread>
#include <utility>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::files {

void FilesApp::buildSplitPane(FlexItem* rightSheet) {
  // Optional Secondary Split Pane (F3 / top-right Columns2 icon)
  rightSheet->addChild(ui::Divider(true).ref(m_splitPaneSep).visible(false), 0.0);

  m_splitListView = new VirtualList();
  m_splitListView->setRowHeight(T::ControlSize::RowDefault + T::Space::Xxs);
  m_splitListView->setSpacing(T::Space::Xxs);
  m_splitListView->setRowFactory([this](QQuickItem* p) { return CompactDirRow::create(this, 3, p); });

  rightSheet->addChild(
      ui::VStack()
          .ref(m_splitPaneWrap)
          .visible(false)
          .children(
              ui::HStack()
                  .padding(T::Space::None, T::Space::Md)
                  .spacing(T::Space::Xs + T::Space::Xxs)
                  .align(FlexAlign::Center)
                  .fixedHeight(T::ControlSize::Lg + T::Space::Xxs)
                  .children(
                      makeIconButton(IconId::ArrowUp, [this]() { splitPaneGoUp(); }, T::ControlSize::Sm, 14.0),
                      ui::Text()
                          .ref(m_splitPathLbl)
                          .font(T::Type::BodySm, QFont::Medium)
                          .color(ColorRole::Text)
                          .elide(TextElide::Left)
                          .grow(1.0),
                      makeWindowControlButton(IconId::X, [this]() { toggleSplitPane(); })),
              ui::Divider(false),
              ui::Child(m_splitListView, 1.0)),
      0.85);
}

void FilesApp::buildPreviewPane(FlexItem* rightSheet) {
  // Collapsible Right Preview Pane (hidden by default; toggle with F8 / Space)
  rightSheet->addChild(ui::Divider(true).ref(m_previewSep).visible(m_previewOpen), 0.0);

  m_prevImg = new ImageView();
  m_prevImg->setFit(ImageFit::Contain);
  m_prevImg->setFixedSize(148.0, 148.0);

  auto makePrevMeta = [](const QString& key, Label*& outVal) -> ui::Child {
    return ui::HStack().children(
        ui::Text(key)
            .fontSize(T::Type::Label)
            .color(ColorRole::TextMuted),
        ui::Text()
            .ref(outVal)
            .font(T::Type::Label, QFont::Medium)
            .color(ColorRole::Text)
            .align(TextAlign::End)
            .elide(TextElide::Left)
            .grow(1.0));
  };

  rightSheet->addChild(
      ui::VStack()
          .ref(m_previewPane)
          .fixedWidth(kPreviewPaneW)
          .padding(T::Space::Md, T::Space::Md + T::Space::Xxs)
          .spacing(T::Space::Sm + T::Space::Xxs)
          .visible(m_previewOpen)
          .children(
              // Header: [Eye] Preview ... (×)
              ui::HStack()
                  .align(FlexAlign::Center)
                  .spacing(T::Space::Sm)
                  .children(
                      ui::Icon(IconId::Eye)
                          .iconSize(15.0)
                          .color(ColorRole::TextMuted),
                      ui::Text(QStringLiteral("Preview"))
                          .font(T::Type::BodySm, QFont::DemiBold)
                          .color(ColorRole::Text)
                          .grow(1.0),
                      makeWindowControlButton(IconId::X, [this]() { togglePreview(); })),
              // Empty state: muted prompt when no item is selected
              ui::Text(QStringLiteral("Select an item to preview"))
                  .ref(m_prevEmptyLbl)
                  .fontSize(T::Type::BodySm)
                  .color(ColorRole::TextMuted),
              // Details section: shown ONLY when an item is selected
              ui::VStack()
                  .ref(m_prevDetailsBox)
                  .spacing(T::Space::Sm + T::Space::Xxs)
                  .visible(false)
                  .children(
                      ui::VStack()
                          .bg(ColorRole::Surface, T::Radius::Xl)
                          .padding(T::Space::Md + T::Space::Xxs, T::Space::Md + T::Space::Xxs)
                          .fixedHeight(176.0)
                          .align(FlexAlign::Center)
                          .justify(FlexJustify::Center)
                          .children(m_prevImg),
                      ui::Text()
                          .ref(m_prevNameLbl)
                          .font(T::Type::Body, QFont::DemiBold)
                          .color(ColorRole::Text)
                          .elide(TextElide::Right),
                      ui::Text()
                          .ref(m_prevTypeLbl)
                          .fontSize(T::Type::Label)
                          .color(ColorRole::TextMuted),
                      ui::Divider(false),
                      makePrevMeta(QStringLiteral("Size"), m_prevSizeLbl),
                      makePrevMeta(QStringLiteral("Modified"), m_prevModLbl),
                      makePrevMeta(QStringLiteral("Location"), m_prevLocLbl),
                      ui::VStack()
                          .ref(m_prevTextWrap)
                          .bg(ColorRole::Surface, T::Radius::Md)
                          .padding(T::Space::Sm, T::Space::Sm + T::Space::Xxs)
                          .visible(false)
                          .children(
                              ui::Text()
                                  .ref(m_prevTextLbl)
                                  .fontSize(T::Type::Caption)
                                  .mono(true)
                                  .color(ColorRole::TextSecondary)
                                  .wrap(true)
                                  .maxLines(10)
                                  .fixedWidth(226.0))),
              ui::Spacer(1.0),
              // Bottom Action Row: borderless tonal [Open] and [Open With...]
              ui::HStack()
                  .spacing(T::Space::Sm)
                  .children(
                      ui::Btn(QStringLiteral("Open"))
                          .ref(m_prevOpenBtn)
                          .font(T::Type::BodySm, QFont::Medium)
                          .variant(ButtonVariant::Subtle)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Lg)
                          .enabled(false)
                          .onClick([this]() { activateSelected(); })
                          .grow(1.0),
                      ui::Btn(QStringLiteral("Open With..."))
                          .ref(m_prevOpenWithBtn)
                          .font(T::Type::BodySm, QFont::Normal)
                          .variant(ButtonVariant::Ghost)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Lg)
                          .enabled(false)
                          .onClick([this]() { openWithMenu(); })
                          .grow(1.0))),
      0.0);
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
