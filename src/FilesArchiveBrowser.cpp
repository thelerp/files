#include "FilesArchiveBrowser.hpp"

#include "FileEngine.hpp"
#include "FilesShared.hpp"
#include "FileTypes.h"
#include "GioHelpers.h"
#include "operations/archive_service.h"

#include <QFileInfo>
#include <QPointer>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace lerp::kit;

namespace lerp::files {

namespace {

struct ArchiveBrowserSession : std::enable_shared_from_this<ArchiveBrowserSession> {
  QPointer<Window> win;
  QString archivePath;
  QString archiveName;
  QString destParent;
  ArchiveBrowserCallbacks cb;

  std::shared_ptr<luciole::ArchiveService> service;
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);

  bool passwordPromptActive = false;
  std::uint64_t lastPasswordReqId = 0;
  bool extractingLocally = false;
  bool openingMember = false;
  QString openingMemberName;

  std::string currentDir;
  QString searchQuery;
  std::unordered_set<std::string> selectedPaths;
  std::vector<std::size_t> visibleIndices;

  // Live UI widget pointers (rebound whenever the sheet is built or re-presented).
  QPointer<FlexItem> root;
  QPointer<Label> badgeLbl;
  QPointer<FlexItem> badgeRoot;
  QPointer<Label> summaryLbl;
  QPointer<Button> upBtn;
  QPointer<BreadcrumbBar> breadcrumbs;
  QPointer<SearchField> searchField;
  QPointer<InlineMessage> statusMsg;
  QPointer<FlexItem> loadingWrap;
  QPointer<Spinner> spinner;
  QPointer<Label> loadingLbl;
  QPointer<ProgressBar> progressBar;
  QPointer<FlexItem> listWrap;
  QPointer<VirtualList> list;
  QPointer<StatusPage> emptyPage;
  QPointer<Label> footerStatusLbl;
  QPointer<Button> extractSelBtn;
  QPointer<Button> extractAllBtn;

  void notifyToast(const QString& msg, ToastTone tone) const {
    if (cb.onToast) {
      cb.onToast(msg, tone);
    } else if (win) {
      win->showToast(msg, tone);
    }
  }

  void shutdownAndCancel() {
    *alive = false;
    if (service) {
      service->setChangedCallback({});
      service->cancel();
    }
  }

  void rebuildBreadcrumbs() {
    if (!breadcrumbs) return;
    std::vector<BreadcrumbBar::Crumb> crumbs;
    crumbs.emplace_back(QString{}, archiveName, IconId::Archive);

    if (!currentDir.empty()) {
      const QString rel = QString::fromUtf8(currentDir.data(), static_cast<qsizetype>(currentDir.size()));
      const QStringList parts = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
      QString acc;
      for (const QString& part : parts) {
        if (!acc.isEmpty()) acc += QLatin1Char('/');
        acc += part;
        crumbs.emplace_back(acc, part, IconId::None);
      }
    }
    breadcrumbs->setCrumbs(crumbs);
    if (upBtn) {
      upBtn->setEnabled(!currentDir.empty());
    }
  }

  void rebuildVisibleEntries() {
    visibleIndices.clear();
    const auto cat = service ? service->catalog() : nullptr;
    if (!cat) {
      if (list) list->setCount(0);
      return;
    }

    const QString needle = searchQuery.trimmed();
    const bool searching = !needle.isEmpty();

    for (std::size_t i = 0; i < cat->entries.size(); ++i) {
      const auto& e = cat->entries[i];
      if (searching) {
        const QString display = QString::fromStdString(e.displayName.empty() ? e.name : e.displayName);
        const QString pathQ = QString::fromUtf8(e.path.data(), static_cast<qsizetype>(e.path.size()));
        if (!display.contains(needle, Qt::CaseInsensitive) &&
            !pathQ.contains(needle, Qt::CaseInsensitive)) {
          continue;
        }
      } else {
        if (e.parent != currentDir) continue;
      }
      visibleIndices.push_back(i);
    }

    std::sort(visibleIndices.begin(), visibleIndices.end(), [&](std::size_t a, std::size_t b) {
      const auto& ea = cat->entries[a];
      const auto& eb = cat->entries[b];
      const bool dirA = (ea.kind == luciole::ArchiveEntryKind::Directory);
      const bool dirB = (eb.kind == luciole::ArchiveEntryKind::Directory);
      if (dirA != dirB) return dirA;
      const QString nameA = QString::fromStdString(ea.displayName.empty() ? ea.name : ea.displayName);
      const QString nameB = QString::fromStdString(eb.displayName.empty() ? eb.name : eb.displayName);
      return naturalCompare(nameA, nameB) < 0;
    });

    if (searchField) {
      if (searching) {
        searchField->setShowZeroMatches(true);
        searchField->setMatchCount(visibleIndices.empty() ? 0 : 1, static_cast<int>(visibleIndices.size()));
      } else {
        searchField->setShowZeroMatches(false);
        searchField->setMatchCount(0, 0);
      }
    }

    if (list) {
      list->setCount(static_cast<int>(visibleIndices.size()));
      list->refreshVisible();
    }
  }

  void syncFooter() {
    const bool hasCatalog = service && service->catalog() != nullptr;
    const bool busy = service && service->busy();
    const std::size_t selCount = selectedPaths.size();

    if (footerStatusLbl) {
      if (openingMember && busy) {
        footerStatusLbl->setText(QStringLiteral("Opening %1…").arg(openingMemberName));
      } else if (extractingLocally && busy) {
        footerStatusLbl->setText(QStringLiteral("Extracting…"));
      } else if (selCount > 0) {
        footerStatusLbl->setText(selCount == 1
                                     ? QStringLiteral("1 item selected")
                                     : QStringLiteral("%1 items selected").arg(selCount));
      } else if (hasCatalog) {
        footerStatusLbl->setText(QStringLiteral("%1 shown").arg(visibleIndices.size()));
      } else {
        footerStatusLbl->setText(QString{});
      }
    }

    if (extractSelBtn) {
      extractSelBtn->setText(selCount > 0
                                 ? QStringLiteral("Extract Selected (%1)").arg(selCount)
                                 : QStringLiteral("Extract Selected"));
      extractSelBtn->setEnabled(hasCatalog && !busy && selCount > 0);
    }
    if (extractAllBtn) {
      extractAllBtn->setEnabled(hasCatalog && !busy);
    }
  }

  void syncSummary() {
    const auto cat = service ? service->catalog() : nullptr;
    if (!cat) {
      if (badgeRoot) badgeRoot->setVisibleInLayout(false);
      if (summaryLbl) summaryLbl->setText(QStringLiteral("Inspecting archive…"));
      return;
    }

    QString fmtLabel = QString::fromStdString(cat->format).trimmed().toUpper();
    const QString compLabel = QString::fromStdString(cat->compression).trimmed().toUpper();
    if (!compLabel.isEmpty() && !fmtLabel.contains(compLabel, Qt::CaseInsensitive)) {
      fmtLabel = fmtLabel.isEmpty() ? compLabel : QStringLiteral("%1 · %2").arg(fmtLabel, compLabel);
    }
    if (badgeLbl && badgeRoot) {
      if (!fmtLabel.isEmpty()) {
        badgeLbl->setText(fmtLabel);
        badgeRoot->setVisibleInLayout(true);
      } else {
        badgeRoot->setVisibleInLayout(false);
      }
    }

    if (summaryLbl) {
      QStringList parts;
      const std::size_t n = cat->entries.size();
      parts << (n == 1 ? QStringLiteral("1 entry") : QStringLiteral("%1 entries").arg(n));
      if (cat->expandedBytes > 0) {
        parts << QStringLiteral("%1 expanded").arg(formatBytes(static_cast<qint64>(cat->expandedBytes)));
      }
      if (cat->archiveBytes > 0) {
        parts << QStringLiteral("%1 archive").arg(formatBytes(static_cast<qint64>(cat->archiveBytes)));
      }
      if (cat->encrypted) {
        parts << QStringLiteral("Encrypted");
      }
      summaryLbl->setText(parts.join(QStringLiteral("  ·  ")));
    }
  }

  void triggerExtract(bool selectedOnly) {
    if (!service || !service->catalog() || service->busy()) return;
    std::vector<std::string> selected;
    if (selectedOnly) {
      selected.assign(selectedPaths.begin(), selectedPaths.end());
      std::sort(selected.begin(), selected.end());
      if (selected.empty()) return;
    }

    if (cb.onExtract) {
      auto fn = cb.onExtract;
      const QString arch = archivePath;
      const QString dest = destParent;
      if (win) win->hideOverlay();
      fn(arch, dest, std::move(selected));
      return;
    }

    // Fallback: run extraction directly inside this ArchiveService.
    const QFileInfo fi(archivePath);
    QString folderName = fi.completeBaseName();
    if (folderName.endsWith(QLatin1String(".tar"), Qt::CaseInsensitive)) {
      folderName.chop(4);
    }
    if (folderName.isEmpty()) folderName = QStringLiteral("Extracted");
    const luciole::Location destFolder = FileEngine::locationFromLocalPath(destParent + QLatin1Char('/') + folderName);

    extractingLocally = true;
    service->extract(FileEngine::locationFromLocalPath(archivePath), destFolder, std::move(selected),
                     service->catalog());
    syncUi();
  }

  void openArchiveEntry(const luciole::ArchiveEntry& entry) {
    if (!service || service->busy()) return;
    if (entry.kind == luciole::ArchiveEntryKind::Directory) {
      currentDir = entry.path;
      if (!searchQuery.isEmpty()) {
        searchQuery.clear();
        if (searchField) searchField->clear();
      }
      rebuildBreadcrumbs();
      rebuildVisibleEntries();
      if (list) list->scrollToIndex(0);
      syncUi();
      return;
    }
    openingMember = true;
    openingMemberName = QString::fromStdString(entry.displayName.empty() ? entry.name : entry.displayName);
    if (!service->openMember(entry.path)) {
      openingMember = false;
      notifyToast(QStringLiteral("Could not open %1").arg(openingMemberName), ToastTone::Warning);
    }
    syncUi();
  }

  void handleServiceChanged();
  void syncUi();
  void presentSheet();
};

class ArchiveEntryRow final : public VirtualRow {
public:
  ArchiveEntryRow(QQuickItem* parent, std::weak_ptr<ArchiveBrowserSession> weakSession)
      : m_weak(std::move(weakSession)) {
    m_root = new FlexItem(FlexDirection::Row, parent);
    m_root->setFixedHeight(Tokens::ControlSize::RowDefault);
    m_root->setPadding(Tokens::Space::None, Tokens::Space::Sm);
    m_root->setSpacing(Tokens::Space::Sm);
    m_root->setAlign(FlexAlign::Center);
    m_root->setRadius(Tokens::Radius::Md);
    m_root->setHoverRole(ColorRole::HoverOverlay);

    m_check = new CheckBox();
    m_check->setOnToggled([this](bool checked) {
      auto s = m_weak.lock();
      if (!s || !*s->alive || m_entryPath.empty()) return;
      if (checked) s->selectedPaths.insert(m_entryPath);
      else s->selectedPaths.erase(m_entryPath);
      s->syncFooter();
    });
    m_root->addChild(m_check, 0.0);

    m_icon = new Icon();
    m_icon->setSize(16.0);
    m_icon->setColorRole(ColorRole::TextMuted);
    m_root->addChild(m_icon, 0.0);

    auto* textCol = new FlexItem(FlexDirection::Column);
    textCol->setSpacing(Tokens::Space::None);
    textCol->setAlign(FlexAlign::Stretch);

    m_nameLbl = new Label();
    m_nameLbl->setFontSize(Tokens::Type::BodySm);
    m_nameLbl->setColorRole(ColorRole::Text);
    m_nameLbl->setElide(TextElide::Middle);
    textCol->addChild(m_nameLbl, 0.0);

    m_subLbl = new Label();
    m_subLbl->setFontSize(Tokens::Type::Caption);
    m_subLbl->setColorRole(ColorRole::TextMuted);
    m_subLbl->setElide(TextElide::Middle);
    m_subLbl->setVisibleInLayout(false);
    textCol->addChild(m_subLbl, 0.0);

    m_root->addChild(textCol, 1.0);

    m_lockIcon = new Icon();
    m_lockIcon->setIcon(IconId::Lock);
    m_lockIcon->setSize(13.0);
    m_lockIcon->setColorRole(ColorRole::TextSubtle);
    m_lockIcon->setVisibleInLayout(false);
    m_root->addChild(m_lockIcon, 0.0);

    m_sizeLbl = new Label();
    m_sizeLbl->setFontSize(Tokens::Type::Label);
    m_sizeLbl->setColorRole(ColorRole::TextMuted);
    m_sizeLbl->setTextAlign(TextAlign::End);
    m_root->addChild(m_sizeLbl, 0.0);

    m_openBtn = makeIconButton(
        IconId::ArrowRight,
        [this]() {
          auto s = m_weak.lock();
          if (!s || !*s->alive || !s->service) return;
          const auto cat = s->service->catalog();
          if (!cat || m_catIndex >= cat->entries.size()) return;
          s->openArchiveEntry(cat->entries[m_catIndex]);
        },
        Tokens::ControlSize::Xs, 13.0, ButtonVariant::Ghost);
    m_root->addChild(m_openBtn, 0.0);

    m_root->setOnClick([this]() {
      auto s = m_weak.lock();
      if (!s || !*s->alive || !s->service) return;
      const auto cat = s->service->catalog();
      if (!cat || m_catIndex >= cat->entries.size()) return;
      const auto& entry = cat->entries[m_catIndex];
      if (entry.kind == luciole::ArchiveEntryKind::Directory) {
        s->openArchiveEntry(entry);
      } else {
        const bool nowChecked = !s->selectedPaths.contains(entry.path);
        if (nowChecked) s->selectedPaths.insert(entry.path);
        else s->selectedPaths.erase(entry.path);
        m_check->setChecked(nowChecked);
        s->syncFooter();
      }
    });

    m_root->setOnDoubleClick([this]() {
      auto s = m_weak.lock();
      if (!s || !*s->alive || !s->service) return;
      const auto cat = s->service->catalog();
      if (!cat || m_catIndex >= cat->entries.size()) return;
      s->openArchiveEntry(cat->entries[m_catIndex]);
    });
  }

  QQuickItem* rootItem() const noexcept override { return m_root; }

  void bind(int index) override {
    auto s = m_weak.lock();
    if (!s || !*s->alive || !s->service) return;
    const auto cat = s->service->catalog();
    if (!cat || index < 0 || static_cast<std::size_t>(index) >= s->visibleIndices.size()) return;

    m_catIndex = s->visibleIndices[static_cast<std::size_t>(index)];
    const auto& e = cat->entries[m_catIndex];
    m_entryPath = e.path;

    const bool isDir = (e.kind == luciole::ArchiveEntryKind::Directory);
    const bool isLink = (e.kind == luciole::ArchiveEntryKind::Symlink ||
                         e.kind == luciole::ArchiveEntryKind::Hardlink);

    m_check->setChecked(s->selectedPaths.contains(e.path));

    if (isDir) {
      m_icon->setIcon(IconId::Folder);
    } else if (isLink) {
      m_icon->setIcon(IconId::Share);
    } else {
      m_icon->setIcon(IconId::FileText);
    }

    const QString nameQ = QString::fromStdString(e.displayName.empty() ? e.name : e.displayName);
    m_nameLbl->setText(nameQ);
    m_nameLbl->setFontWeight(isDir ? QFont::DemiBold : QFont::Normal);

    QString sub;
    if (!s->searchQuery.trimmed().isEmpty() && !e.parent.empty()) {
      sub = QString::fromUtf8(e.parent.data(), static_cast<qsizetype>(e.parent.size()));
    } else if (isLink && !e.link.empty()) {
      sub = QStringLiteral("→ ") + QString::fromUtf8(e.link.data(), static_cast<qsizetype>(e.link.size()));
    }
    m_subLbl->setText(sub);
    m_subLbl->setVisibleInLayout(!sub.isEmpty());

    m_lockIcon->setVisibleInLayout(e.encrypted);

    if (isDir) {
      m_sizeLbl->setText(QStringLiteral("Folder"));
    } else if (isLink) {
      m_sizeLbl->setText(QStringLiteral("Link"));
    } else if (e.size.has_value()) {
      m_sizeLbl->setText(formatBytes(static_cast<qint64>(*e.size)));
    } else {
      m_sizeLbl->setText(QStringLiteral("—"));
    }

    m_openBtn->setIcon(isDir ? IconId::ChevR : IconId::Eye);
    m_openBtn->setVisibleInLayout(!isLink);
  }

private:
  std::weak_ptr<ArchiveBrowserSession> m_weak;
  FlexItem* m_root = nullptr;
  CheckBox* m_check = nullptr;
  Icon* m_icon = nullptr;
  Label* m_nameLbl = nullptr;
  Label* m_subLbl = nullptr;
  Icon* m_lockIcon = nullptr;
  Label* m_sizeLbl = nullptr;
  Button* m_openBtn = nullptr;
  std::string m_entryPath;
  std::size_t m_catIndex = 0;
};

void ArchiveBrowserSession::syncUi() {
  if (!*alive || !service) return;

  syncSummary();
  rebuildBreadcrumbs();

  const auto phase = service->phase();
  const auto cat = service->catalog();
  const auto& err = service->error();

  const bool showLoading =
      (phase == luciole::ArchivePhase::Reading && !cat) ||
      (extractingLocally && (phase == luciole::ArchivePhase::Extracting ||
                             phase == luciole::ArchivePhase::Transferring ||
                             phase == luciole::ArchivePhase::Cleaning));

  if (statusMsg) {
    if (err && err->kind != luciole::FileErrorKind::Cancelled) {
      statusMsg->setTone(MessageTone::Danger);
      statusMsg->setTitle(QStringLiteral("Archive Error"));
      statusMsg->setText(QString::fromStdString(err->message));
      statusMsg->setRevealed(true);
      statusMsg->setVisibleInLayout(true);
    } else {
      statusMsg->setVisibleInLayout(false);
    }
  }

  if (loadingWrap) {
    loadingWrap->setVisibleInLayout(showLoading);
    if (spinner) spinner->setSpinning(showLoading);
    if (showLoading) {
      if (loadingLbl) {
        if (extractingLocally) {
          loadingLbl->setText(phase == luciole::ArchivePhase::Transferring
                                  ? QStringLiteral("Finishing extraction…")
                                  : QStringLiteral("Extracting archive…"));
        } else {
          loadingLbl->setText(QStringLiteral("Reading archive contents…"));
        }
      }
      if (progressBar) {
        const std::uint64_t totalB = service->totalBytes();
        if (totalB > 0) {
          progressBar->setIndeterminate(false);
          progressBar->setFraction(std::clamp(static_cast<double>(service->bytes()) / static_cast<double>(totalB),
                                              0.0, 1.0));
        } else {
          progressBar->setIndeterminate(true);
        }
      }
    }
  }

  const bool showEmpty = !showLoading && cat != nullptr && visibleIndices.empty();
  const bool showList = !showLoading && cat != nullptr && !visibleIndices.empty();

  if (listWrap) listWrap->setVisibleInLayout(showList);
  if (emptyPage) {
    emptyPage->setVisibleInLayout(showEmpty);
    if (showEmpty) {
      if (!searchQuery.trimmed().isEmpty()) {
        emptyPage->setTitle(QStringLiteral("No Matching Entries"));
        emptyPage->setDescription(QStringLiteral("No files or folders match \"%1\".").arg(searchQuery.trimmed()));
      } else {
        emptyPage->setTitle(QStringLiteral("Empty Folder"));
        emptyPage->setDescription(QStringLiteral("This folder inside the archive contains no entries."));
      }
    }
  }

  syncFooter();
  if (root) root->markLayoutDirty();
}

void ArchiveBrowserSession::handleServiceChanged() {
  if (!*alive || !service) return;

  const auto phase = service->phase();

  // Handle password prompt without killing the ArchiveService.
  if (phase == luciole::ArchivePhase::WaitingPassword) {
    const auto req = service->passwordRequest();
    if (req && req->id != lastPasswordReqId && win) {
      lastPasswordReqId = req->id;
      passwordPromptActive = true;
      auto self = shared_from_this();
      const auto reqId = req->id;
      const auto reqFmt = req->format;

      InputDialogSpec spec;
      spec.title = req->retry ? QStringLiteral("Incorrect Password") : QStringLiteral("Password Required");
      spec.subtitle = req->retry
          ? QStringLiteral("That password did not unlock %1. Please try again.").arg(archiveName)
          : QStringLiteral("Enter the password to unlock %1.").arg(archiveName);
      spec.placeholder = QStringLiteral("Archive password");
      spec.confirmLabel = QStringLiteral("Unlock");
      spec.passwordMode = true;
      spec.width = 400.0;
      spec.validate = [reqFmt](const QString& val) -> QString {
        if (val.isEmpty()) return QStringLiteral("Please enter a password.");
        if (auto problem = luciole::archivePasswordProblem(val.toStdString(), reqFmt)) {
          return QString::fromStdString(*problem);
        }
        return {};
      };
      spec.onAccept = [self, reqId](const QString& pw) {
        self->passwordPromptActive = false;
        if (!*self->alive || !self->service) return;
        self->service->providePassword(reqId, pw.toStdString());
        self->presentSheet();
      };
      spec.onCancel = [self]() {
        self->passwordPromptActive = false;
        if (!*self->alive || !self->service) return;
        self->openingMember = false;
        self->extractingLocally = false;
        self->service->cancel();
        if (self->service->catalog()) {
          self->presentSheet();
        } else {
          self->shutdownAndCancel();
        }
      };
      showInputDialog(win.data(), spec);
    }
    return;
  }

  if (phase == luciole::ArchivePhase::Idle) {
    if (openingMember) {
      openingMember = false;
      if (auto member = service->takeOpenedMember()) {
        const QString localPath = FileEngine::localPathFromLocation(member->location);
        if (cb.onOpenMember) {
          cb.onOpenMember(localPath);
        } else {
          std::string launchErr;
          if (!gio::launchPath(localPath.toStdString(), &launchErr)) {
            notifyToast(launchErr.empty()
                            ? QStringLiteral("Could not open %1").arg(openingMemberName)
                            : QString::fromStdString(launchErr),
                        ToastTone::Danger);
          }
        }
      } else if (service->error() && service->error()->kind != luciole::FileErrorKind::Cancelled) {
        notifyToast(QString::fromStdString(service->error()->message), ToastTone::Danger);
      }
    }

    if (extractingLocally) {
      extractingLocally = false;
      if (service->error()) {
        if (service->error()->kind != luciole::FileErrorKind::Cancelled) {
          notifyToast(QString::fromStdString(service->error()->message), ToastTone::Danger);
        }
      } else {
        notifyToast(QStringLiteral("Extracted %1").arg(archiveName), ToastTone::Success);
      }
    }

    if (service->catalog()) {
      rebuildVisibleEntries();
    }
  }

  syncUi();
}

void ArchiveBrowserSession::presentSheet() {
  if (!win || !*alive) return;

  const qreal bodyH = std::min<qreal>(500.0, std::max<qreal>(320.0, win->height() - 150.0));
  auto* body = new FlexItem(FlexDirection::Column);
  body->setFixedHeight(bodyH);
  body->setSpacing(Tokens::Space::Md);
  root = body;

  // 1. Header Summary Card
  auto* summaryCard = new FlexItem(FlexDirection::Column);
  summaryCard->setBackground(ColorRole::Surface, Tokens::Radius::Card);
  summaryCard->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
  summaryCard->setSpacing(Tokens::Space::Xs);

  auto* titleRow = new FlexItem(FlexDirection::Row);
  titleRow->setAlign(FlexAlign::Center);
  titleRow->setSpacing(Tokens::Space::Sm);

  auto* archIcon = new Icon();
  archIcon->setIcon(IconId::Archive);
  archIcon->setSize(18.0);
  archIcon->setColorRole(ColorRole::TextMuted);
  titleRow->addChild(archIcon, 0.0);

  auto* nameLbl = new Label();
  nameLbl->setText(archiveName);
  nameLbl->setFontSize(Tokens::Type::TitleSm);
  nameLbl->setFontWeight(QFont::DemiBold);
  nameLbl->setColorRole(ColorRole::Text);
  nameLbl->setElide(TextElide::Middle);
  titleRow->addChild(nameLbl, 1.0);

  const BadgeHandles badge = makeBadge(QString{}, ColorRole::SurfaceHigh, ColorRole::TextSecondary);
  badge.root->setVisibleInLayout(false);
  badgeRoot = badge.root;
  badgeLbl = badge.label;
  titleRow->addChild(badge.root, 0.0);
  summaryCard->addChild(titleRow, 0.0);

  auto* sumLbl = new Label();
  sumLbl->setText(QStringLiteral("Inspecting archive…"));
  sumLbl->setFontSize(Tokens::Type::Label);
  sumLbl->setColorRole(ColorRole::TextMuted);
  sumLbl->setElide(TextElide::Right);
  summaryLbl = sumLbl;
  summaryCard->addChild(sumLbl, 0.0);

  body->addChild(summaryCard, 0.0);

  // 2. Navigation (Up + BreadcrumbBar) & Search Filter
  auto* navBar = new FlexItem(FlexDirection::Row);
  navBar->setAlign(FlexAlign::Center);
  navBar->setSpacing(Tokens::Space::Xs);

  std::weak_ptr<ArchiveBrowserSession> weakSelf = shared_from_this();

  auto* up = makeIconButton(
      IconId::ArrowUp,
      [weakSelf]() {
        auto s = weakSelf.lock();
        if (!s || !*s->alive || s->currentDir.empty()) return;
        const auto slash = s->currentDir.rfind('/');
        s->currentDir = (slash == std::string::npos) ? std::string{} : s->currentDir.substr(0, slash);
        s->rebuildBreadcrumbs();
        s->rebuildVisibleEntries();
        if (s->list) s->list->scrollToIndex(0);
        s->syncUi();
      },
      Tokens::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  up->setEnabled(!currentDir.empty());
  upBtn = up;
  navBar->addChild(up, 0.0);

  auto* crumbs = new BreadcrumbBar();
  crumbs->setOnCrumbClicked([weakSelf](int, const QString& id) {
    auto s = weakSelf.lock();
    if (!s || !*s->alive) return;
    s->currentDir = id.toStdString();
    if (!s->searchQuery.isEmpty()) {
      s->searchQuery.clear();
      if (s->searchField) s->searchField->clear();
    }
    s->rebuildBreadcrumbs();
    s->rebuildVisibleEntries();
    if (s->list) s->list->scrollToIndex(0);
    s->syncUi();
  });
  breadcrumbs = crumbs;
  navBar->addChild(crumbs, 1.0);
  body->addChild(navBar, 0.0);

  auto* sf = new SearchField();
  sf->setPlaceholder(QStringLiteral("Filter files inside archive…"));
  sf->setShowNavigation(false);
  if (!searchQuery.isEmpty()) sf->setText(searchQuery);
  sf->setOnTextChanged([weakSelf](const QString& text) {
    auto s = weakSelf.lock();
    if (!s || !*s->alive || s->searchQuery == text) return;
    s->searchQuery = text;
    s->rebuildVisibleEntries();
    s->syncUi();
  });
  searchField = sf;
  body->addChild(sf, 0.0);

  // 3. Inline Error / Status Message
  auto* msg = new InlineMessage();
  msg->setTone(MessageTone::Danger);
  msg->setVisibleInLayout(false);
  statusMsg = msg;
  body->addChild(msg, 0.0);

  // 4. Main Content Area (Loading / VirtualList / Empty State)
  auto* stage = new FlexItem(FlexDirection::Column);
  stage->setBackground(ColorRole::SurfaceLow, Tokens::Radius::Card);
  stage->setPadding(Tokens::Space::Xs, Tokens::Space::Xs);
  stage->setSpacing(Tokens::Space::None);
  stage->setClip(true);

  auto* loadCol = new FlexItem(FlexDirection::Column);
  loadCol->setAlign(FlexAlign::Center);
  loadCol->setJustify(FlexJustify::Center);
  loadCol->setSpacing(Tokens::Space::Md);
  loadCol->setPadding(Tokens::Space::Xl, Tokens::Space::Xl);

  auto* sp = new Spinner();
  sp->setSize(24.0);
  sp->setColorRole(ColorRole::TextMuted);
  spinner = sp;
  loadCol->addChild(sp, 0.0);

  auto* lLbl = new Label();
  lLbl->setText(QStringLiteral("Reading archive contents…"));
  lLbl->setFontSize(Tokens::Type::BodySm);
  lLbl->setColorRole(ColorRole::TextSecondary);
  loadingLbl = lLbl;
  loadCol->addChild(lLbl, 0.0);

  auto* pBar = new ProgressBar();
  pBar->setBarHeight(Tokens::Space::Xs + Tokens::Space::Xxs);
  pBar->setIndeterminate(true);
  pBar->setImplicitWidth(240.0);
  progressBar = pBar;
  loadCol->addChild(pBar, 0.0);

  loadingWrap = loadCol;
  stage->addChild(loadCol, 1.0);

  auto* lWrap = new FlexItem(FlexDirection::Column);
  lWrap->setVisibleInLayout(false);
  auto* vList = new VirtualList();
  vList->setRowHeight(Tokens::ControlSize::RowDefault);
  vList->setSpacing(Tokens::Space::Xxs);
  vList->setRowFactory([weakSelf](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    return std::make_unique<ArchiveEntryRow>(parent, weakSelf);
  });
  list = vList;
  lWrap->addChild(vList, 1.0);
  listWrap = lWrap;
  stage->addChild(lWrap, 1.0);

  auto* empty = new StatusPage();
  empty->setCompact(true);
  empty->setIcon(IconId::Archive, ColorRole::TextMuted);
  empty->setTitle(QStringLiteral("Empty Folder"));
  empty->setVisibleInLayout(false);
  emptyPage = empty;
  stage->addChild(empty, 1.0);

  body->addChild(stage, 1.0);

  // 5. Footer Actions
  auto* footer = new FlexItem(FlexDirection::Row);
  footer->setAlign(FlexAlign::Center);
  footer->setSpacing(Tokens::Space::Sm);

  auto* fLbl = new Label();
  fLbl->setFontSize(Tokens::Type::Caption);
  fLbl->setColorRole(ColorRole::TextMuted);
  fLbl->setElide(TextElide::Right);
  footerStatusLbl = fLbl;
  footer->addChild(fLbl, 1.0);

  auto* selBtn = new Button();
  selBtn->setText(QStringLiteral("Extract Selected"));
  selBtn->setVariant(ButtonVariant::Secondary);
  selBtn->setFontSize(Tokens::Type::BodySm);
  selBtn->setControlHeight(Tokens::ControlSize::Md);
  selBtn->setRadius(Tokens::Radius::Md);
  selBtn->setEnabled(false);
  selBtn->setOnClick([weakSelf]() {
    if (auto s = weakSelf.lock(); s && *s->alive) s->triggerExtract(true);
  });
  extractSelBtn = selBtn;
  footer->addChild(selBtn, 0.0);

  auto* allBtn = new Button();
  allBtn->setText(QStringLiteral("Extract All Here"));
  allBtn->setIcon(IconId::Archive);
  allBtn->setIconSize(14.0);
  allBtn->setVariant(ButtonVariant::Primary);
  allBtn->setFontSize(Tokens::Type::BodySm);
  allBtn->setFontWeight(QFont::DemiBold);
  allBtn->setControlHeight(Tokens::ControlSize::Md);
  allBtn->setRadius(Tokens::Radius::Md);
  allBtn->setEnabled(false);
  allBtn->setOnClick([weakSelf]() {
    if (auto s = weakSelf.lock(); s && *s->alive) s->triggerExtract(false);
  });
  extractAllBtn = allBtn;
  footer->addChild(allBtn, 0.0);

  body->addChild(footer, 0.0);

  rebuildVisibleEntries();
  syncUi();

  auto self = shared_from_this();
  showBottomSheet(win.data(), {
      .title = QStringLiteral("Archive Contents"),
      .content = body,
      .maxWidth = 620.0,
      .maxHeight = 560.0,
      .onDismiss = [self]() {
        if (self->passwordPromptActive) return;
        self->shutdownAndCancel();
      },
  });
}

} // namespace

void showArchiveBrowserSheet(Window* win, const QString& archivePath, ArchiveBrowserCallbacks cb) {
  if (!win || archivePath.isEmpty()) return;

  auto session = std::make_shared<ArchiveBrowserSession>();
  session->win = win;
  session->archivePath = archivePath;
  const QFileInfo fi(archivePath);
  session->archiveName = fi.fileName().isEmpty() ? archivePath : fi.fileName();
  session->destParent = fi.absolutePath();
  session->cb = std::move(cb);
  session->service = std::make_shared<luciole::ArchiveService>();

  std::weak_ptr<ArchiveBrowserSession> weakSession = session;
  auto alive = session->alive;
  session->service->setChangedCallback([weakSession, alive]() {
    if (!*alive) return;
    if (auto s = weakSession.lock()) {
      s->handleServiceChanged();
    }
  });

  session->presentSheet();
  session->service->inspect(FileEngine::locationFromLocalPath(archivePath));
}

} // namespace lerp::files
