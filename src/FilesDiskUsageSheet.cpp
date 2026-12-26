#include "FilesDiskUsageSheet.hpp"

#include "FileEngine.hpp"
#include "FileTypes.h"
#include "fs/disk_usage.h"
#include "lerp/kit/UI.hpp"

#include <QFileInfo>
#include <QLocale>
#include <QPointer>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::files {

namespace {

QString formatCount(std::uint64_t count, const QString& singular, const QString& plural) {
  const QString num = QLocale().toString(static_cast<qulonglong>(count));
  return QStringLiteral("%1 %2").arg(num, count == 1 ? singular : plural);
}

QString formatPartialWarning(const luciole::DiskUsageSnapshot& snap) {
  QStringList reasons;
  if (snap.phase == luciole::DiskUsagePhase::Cancelled) {
    reasons << QStringLiteral("Scan was stopped early");
  }
  if (snap.unavailable > 0) {
    reasons << QStringLiteral("%1 unreadable").arg(formatCount(snap.unavailable, QStringLiteral("item"),
                                                               QStringLiteral("items")));
  }
  if (snap.skippedMounts > 0) {
    reasons << QStringLiteral("%1 on other filesystems skipped")
                   .arg(formatCount(snap.skippedMounts, QStringLiteral("mount"), QStringLiteral("mounts")));
  }
  if (snap.changed > 0) {
    reasons << QStringLiteral("%1 changed during scan")
                   .arg(formatCount(snap.changed, QStringLiteral("folder"), QStringLiteral("folders")));
  }
  if (snap.limited) {
    reasons << QStringLiteral("item limit reached");
  }
  if (snap.overflow) {
    reasons << QStringLiteral("tree size limit reached");
  }
  if (reasons.isEmpty()) {
    return QStringLiteral("Totals may be incomplete.");
  }
  return reasons.join(QStringLiteral("  ·  ")) + QStringLiteral(".");
}

struct DiskUsageSession : std::enable_shared_from_this<DiskUsageSession> {
  QPointer<Window> win;
  QString rootPath;
  DiskUsageCallbacks cb;

  std::shared_ptr<luciole::DiskUsageService> service;
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);

  std::shared_ptr<const luciole::DiskUsageTree> tree;
  std::uint32_t currentNodeIdx = 0;
  std::vector<std::uint32_t> currentChildren;
  std::uint64_t currentParentBytes = 0;

  // Live UI widget pointers
  QPointer<FlexItem> root;
  QPointer<FlexItem> scanningWrap;
  QPointer<Spinner> spinner;
  QPointer<Label> scanStatsLbl;
  QPointer<ProgressBar> scanBar;
  QPointer<Button> stopBtn;

  QPointer<StatusPage> errorPage;

  QPointer<FlexItem> resultWrap;
  QPointer<Button> upBtn;
  QPointer<BreadcrumbBar> breadcrumbs;
  QPointer<Label> sizeMetricLbl;
  QPointer<Label> countsLbl;
  QPointer<InlineMessage> partialMsg;
  QPointer<FlexItem> listWrap;
  QPointer<VirtualList> list;
  QPointer<StatusPage> emptyPage;

  QPointer<Label> footerInfoLbl;
  QPointer<Button> openCurrentBtn;

  void shutdownAndCancel() {
    *alive = false;
    if (service) {
      service->setChangedCallback({});
      service->cancel();
    }
  }

  void openFolderPath(const QString& folderPath) {
    if (folderPath.isEmpty()) return;
    auto fn = cb.onOpenFolder;
    if (win) win->hideOverlay();
    if (fn) fn(folderPath);
  }

  void navigateToNode(std::uint32_t nodeIdx) {
    if (!tree || nodeIdx >= tree->nodes.size()) return;
    currentNodeIdx = nodeIdx;
    const auto span = tree->childrenOf(currentNodeIdx);
    currentChildren.assign(span.begin(), span.end());
    currentParentBytes = tree->nodes[currentNodeIdx].bytes;

    if (upBtn) upBtn->setEnabled(currentNodeIdx != 0);

    if (breadcrumbs) {
      std::vector<BreadcrumbBar::Crumb> crumbs;
      const auto chain = tree->pathIndices(currentNodeIdx);
      for (std::size_t i = 0; i < chain.size(); ++i) {
        const std::uint32_t idx = chain[i];
        QString label;
        if (i == 0) {
          label = formatFolderTitle(rootPath);
        } else {
          const auto sv = tree->nodes[idx].name();
          label = QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
        }
        crumbs.emplace_back(QString::number(idx), label, i == 0 ? IconId::HardDrive : IconId::None);
      }
      breadcrumbs->setCrumbs(crumbs);
    }

    if (sizeMetricLbl) {
      sizeMetricLbl->setText(formatBytes(static_cast<qint64>(currentParentBytes)));
    }
    if (countsLbl) {
      if (const auto* folder = tree->folderOf(currentNodeIdx)) {
        countsLbl->setText(QStringLiteral("%1  ·  %2")
                               .arg(formatCount(folder->files, QStringLiteral("file"), QStringLiteral("files")),
                                    formatCount(folder->folders, QStringLiteral("folder"), QStringLiteral("folders"))));
      } else {
        countsLbl->setText(QString{});
      }
    }

    const bool hasChildren = !currentChildren.empty();
    if (listWrap) listWrap->setVisibleInLayout(hasChildren);
    if (emptyPage) emptyPage->setVisibleInLayout(!hasChildren);

    if (list) {
      list->setCount(static_cast<int>(currentChildren.size()));
      list->scrollToIndex(0);
      list->refreshVisible();
    }

    if (footerInfoLbl) {
      if (tree->filesystemTotalBytes && tree->filesystemFreeBytes && *tree->filesystemTotalBytes > 0) {
        footerInfoLbl->setText(
            QStringLiteral("Volume: %1 free of %2")
                .arg(formatBytes(static_cast<qint64>(*tree->filesystemFreeBytes)),
                     formatBytes(static_cast<qint64>(*tree->filesystemTotalBytes))));
      } else {
        footerInfoLbl->setText(FileEngine::localPathFromLocation(tree->locationOf(currentNodeIdx)));
      }
    }

    if (root) root->markLayoutDirty();
  }

  void syncUi() {
    if (!*alive || !service) return;
    const auto& snap = service->snapshot();

    const bool running = (snap.phase == luciole::DiskUsagePhase::Running);
    const bool hasTree = (snap.tree != nullptr && !snap.tree->nodes.empty());
    const bool failed = (snap.phase == luciole::DiskUsagePhase::Error ||
                         snap.phase == luciole::DiskUsagePhase::Unsupported);

    if (scanningWrap) {
      scanningWrap->setVisibleInLayout(running);
      if (spinner) spinner->setSpinning(running);
      if (running) {
        if (scanStatsLbl) {
          scanStatsLbl->setText(
              QStringLiteral("%1  ·  %2  ·  %3")
                  .arg(formatBytes(static_cast<qint64>(snap.bytes)),
                       formatCount(snap.files, QStringLiteral("file"), QStringLiteral("files")),
                       formatCount(snap.folders, QStringLiteral("folder"), QStringLiteral("folders"))));
        }
        if (stopBtn) stopBtn->setEnabled(!snap.cancelRequested);
      }
    }

    if (errorPage) {
      errorPage->setVisibleInLayout(!running && (failed || !hasTree));
      if (!running && (failed || !hasTree)) {
        if (snap.phase == luciole::DiskUsagePhase::Unsupported) {
          errorPage->setTitle(QStringLiteral("Disk Usage Unavailable"));
          errorPage->setDescription(snap.error.empty()
                                        ? QStringLiteral("Disk usage analysis is only supported on local filesystems.")
                                        : QString::fromStdString(snap.error));
        } else if (snap.phase == luciole::DiskUsagePhase::Cancelled) {
          errorPage->setTitle(QStringLiteral("Scan Stopped"));
          errorPage->setDescription(QStringLiteral("The scan was cancelled before results were collected."));
        } else {
          errorPage->setTitle(QStringLiteral("Scan Failed"));
          errorPage->setDescription(snap.error.empty()
                                        ? QStringLiteral("Could not analyze disk usage for this folder.")
                                        : QString::fromStdString(snap.error));
        }
      }
    }

    const bool showResults = !running && hasTree;
    if (resultWrap) resultWrap->setVisibleInLayout(showResults);
    if (openCurrentBtn) openCurrentBtn->setEnabled(showResults && static_cast<bool>(cb.onOpenFolder));

    if (showResults) {
      const bool treeChanged = (tree != snap.tree);
      tree = snap.tree;
      if (partialMsg) {
        if (snap.partial()) {
          partialMsg->setTitle(QStringLiteral("Partial Results"));
          partialMsg->setText(formatPartialWarning(snap));
          partialMsg->setRevealed(true);
          partialMsg->setVisibleInLayout(true);
        } else {
          partialMsg->setVisibleInLayout(false);
        }
      }
      if (treeChanged) {
        navigateToNode(0);
      }
    }

    if (root) root->markLayoutDirty();
  }
};

class DiskUsageRow final : public VirtualRow {
public:
  DiskUsageRow(QQuickItem* parent, std::weak_ptr<DiskUsageSession> weakSession)
      : m_weak(std::move(weakSession)) {
    m_openBtn = makeIconButton(
        IconId::Folder,
        [this]() {
          auto s = m_weak.lock();
          if (!s || !*s->alive || !s->tree || m_nodeIdx >= s->tree->nodes.size()) return;
          const QString itemPath = FileEngine::localPathFromLocation(s->tree->locationOf(m_nodeIdx));
          const QString targetDir = s->tree->nodes[m_nodeIdx].directory()
              ? itemPath
              : QFileInfo(itemPath).absolutePath();
          s->openFolderPath(targetDir);
        },
        T::ControlSize::Sm, 14.0, ButtonVariant::Ghost);

    m_trashBtn = makeIconButton(
        IconId::Trash,
        [this]() {
          auto s = m_weak.lock();
          if (!s || !*s->alive || !s->tree || !s->cb.onTrashItem || m_nodeIdx >= s->tree->nodes.size()) return;
          const QString itemPath = FileEngine::localPathFromLocation(s->tree->locationOf(m_nodeIdx));
          s->cb.onTrashItem(itemPath);
        },
        T::ControlSize::Sm, 14.0, ButtonVariant::Ghost);
    m_trashBtn->setVisibleInLayout(false);

    ui::HStack(parent)
        .ref(m_root)
        .fixedHeight(T::ControlSize::RowSpacious)
        .padding(T::Space::Xs, T::Space::Sm)
        .spacing(T::Space::Sm)
        .align(FlexAlign::Center)
        .radius(T::Radius::Md)
        .hover(ColorRole::HoverOverlay)
        .onClick([this]() {
          auto s = m_weak.lock();
          if (!s || !*s->alive || !s->tree || m_nodeIdx >= s->tree->nodes.size()) return;
          if (s->tree->nodes[m_nodeIdx].directory()) {
            s->navigateToNode(m_nodeIdx);
          }
        })
        .children(
            ui::Icon()
                .ref(m_icon)
                .iconSize(18.0)
                .color(ColorRole::TextMuted),
            ui::VStack()
                .spacing(T::Space::Xs)
                .align(FlexAlign::Stretch)
                .grow(1.0)
                .children(
                    ui::HStack()
                        .align(FlexAlign::Center)
                        .spacing(T::Space::Sm)
                        .children(
                            ui::Text()
                                .ref(m_nameLbl)
                                .fontSize(T::Type::BodySm)
                                .color(ColorRole::Text)
                                .elide(TextElide::Middle)
                                .grow(1.0),
                            ui::Text()
                                .ref(m_sizeLbl)
                                .fontSize(T::Type::Label)
                                .color(ColorRole::TextSecondary)
                                .align(TextAlign::End)),
                    ui::UsageBar()
                        .ref(m_bar)
                        .barHeight(T::Space::Xs)
                        .color(ColorRole::Accent)
                        .track(ColorRole::SurfaceHighest)),
            m_openBtn,
            m_trashBtn);
  }

  QQuickItem* rootItem() const noexcept override { return m_root; }

  void bind(int index) override {
    auto s = m_weak.lock();
    if (!s || !*s->alive || !s->tree) return;
    if (index < 0 || static_cast<std::size_t>(index) >= s->currentChildren.size()) return;

    m_nodeIdx = s->currentChildren[static_cast<std::size_t>(index)];
    const auto& node = s->tree->nodes[m_nodeIdx];
    const bool isDir = node.directory();

    m_icon->setIcon(isDir ? IconId::Folder : IconId::FileText);

    const auto sv = node.name();
    m_nameLbl->setText(QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size())));
    m_nameLbl->setFontWeight(isDir ? QFont::DemiBold : QFont::Normal);

    const double ratio = (s->currentParentBytes > 0)
        ? std::clamp(static_cast<double>(node.bytes) / static_cast<double>(s->currentParentBytes), 0.0, 1.0)
        : 0.0;
    const double pct = ratio * 100.0;
    const QString pctText = (pct > 0.0 && pct < 0.1)
        ? QStringLiteral("< 0.1%")
        : QStringLiteral("%1%").arg(QString::number(pct, 'f', pct >= 10.0 ? 0 : 1));

    m_sizeLbl->setText(QStringLiteral("%1  ·  %2").arg(formatBytes(static_cast<qint64>(node.bytes)), pctText));
    m_bar->setValue(ratio);

    m_openBtn->setVisibleInLayout(static_cast<bool>(s->cb.onOpenFolder));
    m_trashBtn->setVisibleInLayout(static_cast<bool>(s->cb.onTrashItem));
  }

private:
  std::weak_ptr<DiskUsageSession> m_weak;
  FlexItem* m_root = nullptr;
  Icon* m_icon = nullptr;
  Label* m_nameLbl = nullptr;
  Label* m_sizeLbl = nullptr;
  UsageBar* m_bar = nullptr;
  Button* m_openBtn = nullptr;
  Button* m_trashBtn = nullptr;
  std::uint32_t m_nodeIdx = 0;
};

} // namespace

void showDiskUsageSheet(Window* win, const QString& rootPath, DiskUsageCallbacks cb) {
  if (!win || rootPath.isEmpty()) return;

  auto session = std::make_shared<DiskUsageSession>();
  session->win = win;
  session->rootPath = rootPath;
  session->cb = std::move(cb);
  session->service = std::make_shared<luciole::DiskUsageService>();

  const qreal bodyH = std::min<qreal>(520.0, std::max<qreal>(340.0, win->height() - 150.0));
  std::weak_ptr<DiskUsageSession> weakSession = session;

  Button* up = makeIconButton(
      IconId::ArrowUp,
      [weakSession]() {
        auto s = weakSession.lock();
        if (!s || !*s->alive || !s->tree || s->currentNodeIdx == 0) return;
        const std::uint32_t parentIdx = s->tree->nodes[s->currentNodeIdx].parent;
        if (parentIdx != luciole::kDiskUsageNoParent) {
          s->navigateToNode(parentIdx);
        }
      },
      T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  up->setEnabled(false);
  session->upBtn = up;

  Button* rescanBtn = makeIconButton(
      IconId::Refresh,
      [weakSession]() {
        if (auto s = weakSession.lock(); s && *s->alive && s->service) {
          s->tree.reset();
          s->service->start(FileEngine::locationFromLocalPath(s->rootPath));
        }
      },
      T::ControlSize::Sm, 14.0, ButtonVariant::Ghost);

  auto* vList = new VirtualList();
  vList->setRowHeight(T::ControlSize::RowSpacious);
  vList->setSpacing(T::Space::Xxs);
  vList->setRowFactory([weakSession](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    return std::make_unique<DiskUsageRow>(parent, weakSession);
  });
  session->list = vList;

  FlexItem* body = ui::VStack()
      .ref(session->root)
      .fixedHeight(bodyH)
      .spacing(T::Space::Md)
      .children(
          // 1. Live Scanning Panel
          ui::VStack()
              .ref(session->scanningWrap)
              .align(FlexAlign::Center)
              .justify(FlexJustify::Center)
              .spacing(T::Space::Md)
              .padding(T::Space::Hero, T::Space::Xl)
              .grow(1.0)
              .children(
                  ui::Spinner(28.0)
                      .ref(session->spinner)
                      .color(ColorRole::TextMuted),
                  ui::Text(QStringLiteral("Analyzing %1…").arg(formatFolderTitle(rootPath)))
                      .font(T::Type::TitleSm, QFont::DemiBold)
                      .color(ColorRole::Text)
                      .elide(TextElide::Middle),
                  ui::Text(QStringLiteral("Starting scan…"))
                      .ref(session->scanStatsLbl)
                      .fontSize(T::Type::Label)
                      .color(ColorRole::TextMuted),
                  ui::ProgressBar()
                      .ref(session->scanBar)
                      .barHeight(T::Space::Xs + T::Space::Xxs)
                      .indeterminate(true)
                      .width(280.0),
                  ui::Btn(QStringLiteral("Stop"))
                      .ref(session->stopBtn)
                      .variant(ButtonVariant::Secondary)
                      .font(T::Type::BodySm, QFont::Normal)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .onClick([weakSession]() {
                        if (auto s = weakSession.lock(); s && *s->alive && s->service) {
                          s->service->cancel();
                        }
                      })),
          // 2. Error / Unsupported StatusPage
          ui::StatusPage(QStringLiteral("Disk Usage Unavailable"))
              .ref(session->errorPage)
              .compact(true)
              .icon(IconId::HardDrive, ColorRole::TextMuted)
              .primaryAction(QStringLiteral("Scan Again"), [weakSession]() {
                if (auto s = weakSession.lock(); s && *s->alive && s->service) {
                  s->tree.reset();
                  s->service->start(FileEngine::locationFromLocalPath(s->rootPath));
                }
              })
              .visible(false)
              .grow(1.0),
          // 3. Results Container (Header Card + Partial Warning + VirtualList)
          ui::VStack()
              .ref(session->resultWrap)
              .spacing(T::Space::Md)
              .visible(false)
              .grow(1.0)
              .children(
                  // Header Card
                  ui::VStack()
                      .bg(ColorRole::Surface, T::Radius::Card)
                      .padding(T::Space::Sm, T::Space::Md)
                      .spacing(T::Space::Xs)
                      .children(
                          ui::HStack()
                              .align(FlexAlign::Center)
                              .spacing(T::Space::Xs)
                              .children(
                                  up,
                                  ui::BreadcrumbBar()
                                      .ref(session->breadcrumbs)
                                      .onCrumbClicked([weakSession](int, const QString& id) {
                                        auto s = weakSession.lock();
                                        if (!s || !*s->alive || !s->tree) return;
                                        bool ok = false;
                                        const std::uint32_t idx = id.toUInt(&ok);
                                        if (ok && idx < s->tree->nodes.size()) {
                                          s->navigateToNode(idx);
                                        }
                                      })
                                      .grow(1.0),
                                  rescanBtn),
                          ui::HStack()
                              .align(FlexAlign::Center)
                              .spacing(T::Space::Md)
                              .children(
                                  ui::Text(QStringLiteral("0 B"))
                                      .ref(session->sizeMetricLbl)
                                      .font(T::Type::Title, QFont::Bold)
                                      .color(ColorRole::Text),
                                  ui::Text()
                                      .ref(session->countsLbl)
                                      .fontSize(T::Type::Label)
                                      .color(ColorRole::TextMuted)
                                      .elide(TextElide::Right)
                                      .grow(1.0))),
                  // Partial-scan warning InlineMessage
                  ui::InlineMessage()
                      .ref(session->partialMsg)
                      .tone(MessageTone::Warning)
                      .visible(false),
                  // List Stage
                  ui::VStack()
                      .bg(ColorRole::SurfaceLow, T::Radius::Card)
                      .padding(T::Space::Xs, T::Space::Xs)
                      .clip(true)
                      .grow(1.0)
                      .children(
                          ui::VStack()
                              .ref(session->listWrap)
                              .grow(1.0)
                              .children(ui::Child(vList, 1.0)),
                          ui::StatusPage(QStringLiteral("Empty Folder"),
                                         QStringLiteral("No files or subfolders with allocated space here."))
                              .ref(session->emptyPage)
                              .compact(true)
                              .icon(IconId::Folder, ColorRole::TextMuted)
                              .visible(false)
                              .grow(1.0))),
          // 4. Footer Row
          ui::HStack()
              .align(FlexAlign::Center)
              .spacing(T::Space::Sm)
              .children(
                  ui::Text(rootPath)
                      .ref(session->footerInfoLbl)
                      .fontSize(T::Type::Caption)
                      .color(ColorRole::TextMuted)
                      .elide(TextElide::Left)
                      .grow(1.0),
                  ui::Btn(QStringLiteral("Open in Files"))
                      .ref(session->openCurrentBtn)
                      .icon(IconId::Folder)
                      .iconSize(14.0)
                      .variant(ButtonVariant::Secondary)
                      .font(T::Type::BodySm, QFont::Normal)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .enabled(false)
                      .onClick([weakSession]() {
                        auto s = weakSession.lock();
                        if (!s || !*s->alive || !s->tree) return;
                        s->openFolderPath(FileEngine::localPathFromLocation(s->tree->locationOf(s->currentNodeIdx)));
                      }),
                  ui::Btn(QStringLiteral("Close"))
                      .variant(ButtonVariant::Subtle)
                      .font(T::Type::BodySm, QFont::Normal)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .onClick([weakSession]() {
                        if (auto s = weakSession.lock(); s && s->win) {
                          s->win->hideOverlay();
                        }
                      })));

  auto alive = session->alive;
  session->service->setChangedCallback([weakSession, alive]() {
    if (!*alive) return;
    if (auto s = weakSession.lock()) {
      s->syncUi();
    }
  });

  showBottomSheet(win, {
      .title = QStringLiteral("Disk Usage"),
      .content = body,
      .maxWidth = 620.0,
      .maxHeight = 560.0,
      .onDismiss = [session]() { session->shutdownAndCancel(); },
  });

  session->service->start(FileEngine::locationFromLocalPath(rootPath));
  session->syncUi();
}

} // namespace lerp::files
