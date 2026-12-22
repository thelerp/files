#include "FilesDiskUsageSheet.hpp"

#include "FileEngine.hpp"
#include "FileTypes.h"
#include "fs/disk_usage.h"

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
    m_root = new FlexItem(FlexDirection::Row, parent);
    m_root->setFixedHeight(Tokens::ControlSize::RowSpacious);
    m_root->setPadding(Tokens::Space::Xs, Tokens::Space::Sm);
    m_root->setSpacing(Tokens::Space::Sm);
    m_root->setAlign(FlexAlign::Center);
    m_root->setRadius(Tokens::Radius::Md);
    m_root->setHoverRole(ColorRole::HoverOverlay);

    m_icon = new Icon();
    m_icon->setSize(18.0);
    m_icon->setColorRole(ColorRole::TextMuted);
    m_root->addChild(m_icon, 0.0);

    auto* midCol = new FlexItem(FlexDirection::Column);
    midCol->setSpacing(Tokens::Space::Xs);
    midCol->setAlign(FlexAlign::Stretch);

    auto* topRow = new FlexItem(FlexDirection::Row);
    topRow->setAlign(FlexAlign::Center);
    topRow->setSpacing(Tokens::Space::Sm);

    m_nameLbl = new Label();
    m_nameLbl->setFontSize(Tokens::Type::BodySm);
    m_nameLbl->setColorRole(ColorRole::Text);
    m_nameLbl->setElide(TextElide::Middle);
    topRow->addChild(m_nameLbl, 1.0);

    m_sizeLbl = new Label();
    m_sizeLbl->setFontSize(Tokens::Type::Label);
    m_sizeLbl->setColorRole(ColorRole::TextSecondary);
    m_sizeLbl->setTextAlign(TextAlign::End);
    topRow->addChild(m_sizeLbl, 0.0);

    midCol->addChild(topRow, 0.0);

    m_bar = new UsageBar();
    m_bar->setBarHeight(Tokens::Space::Xs);
    m_bar->setColorRole(ColorRole::Accent);
    m_bar->setTrackRole(ColorRole::SurfaceHighest);
    midCol->addChild(m_bar, 0.0);

    m_root->addChild(midCol, 1.0);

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
        Tokens::ControlSize::Sm, 14.0, ButtonVariant::Ghost);
    m_root->addChild(m_openBtn, 0.0);

    m_trashBtn = makeIconButton(
        IconId::Trash,
        [this]() {
          auto s = m_weak.lock();
          if (!s || !*s->alive || !s->tree || !s->cb.onTrashItem || m_nodeIdx >= s->tree->nodes.size()) return;
          const QString itemPath = FileEngine::localPathFromLocation(s->tree->locationOf(m_nodeIdx));
          s->cb.onTrashItem(itemPath);
        },
        Tokens::ControlSize::Sm, 14.0, ButtonVariant::Ghost);
    m_trashBtn->setVisibleInLayout(false);
    m_root->addChild(m_trashBtn, 0.0);

    m_root->setOnClick([this]() {
      auto s = m_weak.lock();
      if (!s || !*s->alive || !s->tree || m_nodeIdx >= s->tree->nodes.size()) return;
      if (s->tree->nodes[m_nodeIdx].directory()) {
        s->navigateToNode(m_nodeIdx);
      }
    });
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
  auto* body = new FlexItem(FlexDirection::Column);
  body->setFixedHeight(bodyH);
  body->setSpacing(Tokens::Space::Md);
  session->root = body;

  std::weak_ptr<DiskUsageSession> weakSession = session;

  // 1. Live Scanning Panel
  auto* scanWrap = new FlexItem(FlexDirection::Column);
  scanWrap->setAlign(FlexAlign::Center);
  scanWrap->setJustify(FlexJustify::Center);
  scanWrap->setSpacing(Tokens::Space::Md);
  scanWrap->setPadding(Tokens::Space::Hero, Tokens::Space::Xl);

  auto* sp = new Spinner();
  sp->setSize(28.0);
  sp->setColorRole(ColorRole::TextMuted);
  session->spinner = sp;
  scanWrap->addChild(sp, 0.0);

  auto* scanTitle = new Label();
  scanTitle->setText(QStringLiteral("Analyzing %1…").arg(formatFolderTitle(rootPath)));
  scanTitle->setFontSize(Tokens::Type::TitleSm);
  scanTitle->setFontWeight(QFont::DemiBold);
  scanTitle->setColorRole(ColorRole::Text);
  scanTitle->setElide(TextElide::Middle);
  scanWrap->addChild(scanTitle, 0.0);

  auto* scanStats = new Label();
  scanStats->setText(QStringLiteral("Starting scan…"));
  scanStats->setFontSize(Tokens::Type::Label);
  scanStats->setColorRole(ColorRole::TextMuted);
  session->scanStatsLbl = scanStats;
  scanWrap->addChild(scanStats, 0.0);

  auto* bar = new ProgressBar();
  bar->setBarHeight(Tokens::Space::Xs + Tokens::Space::Xxs);
  bar->setIndeterminate(true);
  bar->setImplicitWidth(280.0);
  session->scanBar = bar;
  scanWrap->addChild(bar, 0.0);

  auto* stop = new Button();
  stop->setText(QStringLiteral("Stop"));
  stop->setVariant(ButtonVariant::Secondary);
  stop->setFontSize(Tokens::Type::BodySm);
  stop->setControlHeight(Tokens::ControlSize::Md);
  stop->setRadius(Tokens::Radius::Md);
  stop->setOnClick([weakSession]() {
    if (auto s = weakSession.lock(); s && *s->alive && s->service) {
      s->service->cancel();
    }
  });
  session->stopBtn = stop;
  scanWrap->addChild(stop, 0.0);

  session->scanningWrap = scanWrap;
  body->addChild(scanWrap, 1.0);

  // 2. Error / Unsupported StatusPage
  auto* errPage = new StatusPage();
  errPage->setCompact(true);
  errPage->setIcon(IconId::HardDrive, ColorRole::TextMuted);
  errPage->setTitle(QStringLiteral("Disk Usage Unavailable"));
  errPage->setPrimaryAction(QStringLiteral("Scan Again"), [weakSession]() {
    if (auto s = weakSession.lock(); s && *s->alive && s->service) {
      s->tree.reset();
      s->service->start(FileEngine::locationFromLocalPath(s->rootPath));
    }
  });
  errPage->setVisibleInLayout(false);
  session->errorPage = errPage;
  body->addChild(errPage, 1.0);

  // 3. Results Container (Header Card + Partial Warning + VirtualList)
  auto* resWrap = new FlexItem(FlexDirection::Column);
  resWrap->setSpacing(Tokens::Space::Md);
  resWrap->setVisibleInLayout(false);
  session->resultWrap = resWrap;

  // Header Card
  auto* hdrCard = new FlexItem(FlexDirection::Column);
  hdrCard->setBackground(ColorRole::Surface, Tokens::Radius::Card);
  hdrCard->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
  hdrCard->setSpacing(Tokens::Space::Xs);

  auto* pathRow = new FlexItem(FlexDirection::Row);
  pathRow->setAlign(FlexAlign::Center);
  pathRow->setSpacing(Tokens::Space::Xs);

  auto* up = makeIconButton(
      IconId::ArrowUp,
      [weakSession]() {
        auto s = weakSession.lock();
        if (!s || !*s->alive || !s->tree || s->currentNodeIdx == 0) return;
        const std::uint32_t parentIdx = s->tree->nodes[s->currentNodeIdx].parent;
        if (parentIdx != luciole::kDiskUsageNoParent) {
          s->navigateToNode(parentIdx);
        }
      },
      Tokens::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  up->setEnabled(false);
  session->upBtn = up;
  pathRow->addChild(up, 0.0);

  auto* crumbs = new BreadcrumbBar();
  crumbs->setOnCrumbClicked([weakSession](int, const QString& id) {
    auto s = weakSession.lock();
    if (!s || !*s->alive || !s->tree) return;
    bool ok = false;
    const std::uint32_t idx = id.toUInt(&ok);
    if (ok && idx < s->tree->nodes.size()) {
      s->navigateToNode(idx);
    }
  });
  session->breadcrumbs = crumbs;
  pathRow->addChild(crumbs, 1.0);

  auto* rescanBtn = makeIconButton(
      IconId::Refresh,
      [weakSession]() {
        if (auto s = weakSession.lock(); s && *s->alive && s->service) {
          s->tree.reset();
          s->service->start(FileEngine::locationFromLocalPath(s->rootPath));
        }
      },
      Tokens::ControlSize::Sm, 14.0, ButtonVariant::Ghost);
  pathRow->addChild(rescanBtn, 0.0);
  hdrCard->addChild(pathRow, 0.0);

  auto* statsRow = new FlexItem(FlexDirection::Row);
  statsRow->setAlign(FlexAlign::Center);
  statsRow->setSpacing(Tokens::Space::Md);

  auto* sizeLbl = new Label();
  sizeLbl->setText(QStringLiteral("0 B"));
  sizeLbl->setFontSize(Tokens::Type::Title);
  sizeLbl->setFontWeight(QFont::Bold);
  sizeLbl->setColorRole(ColorRole::Text);
  session->sizeMetricLbl = sizeLbl;
  statsRow->addChild(sizeLbl, 0.0);

  auto* cntLbl = new Label();
  cntLbl->setFontSize(Tokens::Type::Label);
  cntLbl->setColorRole(ColorRole::TextMuted);
  cntLbl->setElide(TextElide::Right);
  session->countsLbl = cntLbl;
  statsRow->addChild(cntLbl, 1.0);

  hdrCard->addChild(statsRow, 0.0);
  resWrap->addChild(hdrCard, 0.0);

  // Partial-scan warning InlineMessage
  auto* warn = new InlineMessage();
  warn->setTone(MessageTone::Warning);
  warn->setVisibleInLayout(false);
  session->partialMsg = warn;
  resWrap->addChild(warn, 0.0);

  // List Stage
  auto* stage = new FlexItem(FlexDirection::Column);
  stage->setBackground(ColorRole::SurfaceLow, Tokens::Radius::Card);
  stage->setPadding(Tokens::Space::Xs, Tokens::Space::Xs);
  stage->setClip(true);

  auto* lWrap = new FlexItem(FlexDirection::Column);
  auto* vList = new VirtualList();
  vList->setRowHeight(Tokens::ControlSize::RowSpacious);
  vList->setSpacing(Tokens::Space::Xxs);
  vList->setRowFactory([weakSession](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    return std::make_unique<DiskUsageRow>(parent, weakSession);
  });
  session->list = vList;
  lWrap->addChild(vList, 1.0);
  session->listWrap = lWrap;
  stage->addChild(lWrap, 1.0);

  auto* empty = new StatusPage();
  empty->setCompact(true);
  empty->setIcon(IconId::Folder, ColorRole::TextMuted);
  empty->setTitle(QStringLiteral("Empty Folder"));
  empty->setDescription(QStringLiteral("No files or subfolders with allocated space here."));
  empty->setVisibleInLayout(false);
  session->emptyPage = empty;
  stage->addChild(empty, 1.0);

  resWrap->addChild(stage, 1.0);
  body->addChild(resWrap, 1.0);

  // 4. Footer Row
  auto* footer = new FlexItem(FlexDirection::Row);
  footer->setAlign(FlexAlign::Center);
  footer->setSpacing(Tokens::Space::Sm);

  auto* fLbl = new Label();
  fLbl->setText(rootPath);
  fLbl->setFontSize(Tokens::Type::Caption);
  fLbl->setColorRole(ColorRole::TextMuted);
  fLbl->setElide(TextElide::Left);
  session->footerInfoLbl = fLbl;
  footer->addChild(fLbl, 1.0);

  auto* openBtn = new Button();
  openBtn->setText(QStringLiteral("Open in Files"));
  openBtn->setIcon(IconId::Folder);
  openBtn->setIconSize(14.0);
  openBtn->setVariant(ButtonVariant::Secondary);
  openBtn->setFontSize(Tokens::Type::BodySm);
  openBtn->setControlHeight(Tokens::ControlSize::Md);
  openBtn->setRadius(Tokens::Radius::Md);
  openBtn->setEnabled(false);
  openBtn->setOnClick([weakSession]() {
    auto s = weakSession.lock();
    if (!s || !*s->alive || !s->tree) return;
    s->openFolderPath(FileEngine::localPathFromLocation(s->tree->locationOf(s->currentNodeIdx)));
  });
  session->openCurrentBtn = openBtn;
  footer->addChild(openBtn, 0.0);

  auto* closeBtn = new Button();
  closeBtn->setText(QStringLiteral("Close"));
  closeBtn->setVariant(ButtonVariant::Subtle);
  closeBtn->setFontSize(Tokens::Type::BodySm);
  closeBtn->setControlHeight(Tokens::ControlSize::Md);
  closeBtn->setRadius(Tokens::Radius::Md);
  closeBtn->setOnClick([weakSession]() {
    if (auto s = weakSession.lock(); s && s->win) {
      s->win->hideOverlay();
    }
  });
  footer->addChild(closeBtn, 0.0);

  body->addChild(footer, 0.0);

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
