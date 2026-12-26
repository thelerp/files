#include "FilesArchiveBrowser.hpp"

#include "FileEngine.hpp"
#include "FilesShared.hpp"
#include "FileTypes.h"
#include "GioHelpers.h"
#include "lerp/kit/UI.hpp"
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
namespace T = lerp::kit::Tokens;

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
  bool linkPromptActive = false;
  std::uint64_t lastLinkReqId = 0;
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
    m_openBtn = makeIconButton(
        IconId::ArrowRight,
        [this]() {
          auto s = m_weak.lock();
          if (!s || !*s->alive || !s->service) return;
          const auto cat = s->service->catalog();
          if (!cat || m_catIndex >= cat->entries.size()) return;
          s->openArchiveEntry(cat->entries[m_catIndex]);
        },
        T::ControlSize::Xs, 13.0, ButtonVariant::Ghost);

    ui::HStack(parent)
        .ref(m_root)
        .fixedHeight(T::ControlSize::RowDefault)
        .padding(T::Space::None, T::Space::Sm)
        .spacing(T::Space::Sm)
        .align(FlexAlign::Center)
        .radius(T::Radius::Md)
        .hover(ColorRole::HoverOverlay)
        .also([this](FlexItem* f) {
          f->setOnClick([this]() {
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
          f->setOnDoubleClick([this]() {
            auto s = m_weak.lock();
            if (!s || !*s->alive || !s->service) return;
            const auto cat = s->service->catalog();
            if (!cat || m_catIndex >= cat->entries.size()) return;
            s->openArchiveEntry(cat->entries[m_catIndex]);
          });
        })
        .children(
            ui::Check()
                .ref(m_check)
                .onToggled([this](bool checked) {
                  auto s = m_weak.lock();
                  if (!s || !*s->alive || m_entryPath.empty()) return;
                  if (checked) s->selectedPaths.insert(m_entryPath);
                  else s->selectedPaths.erase(m_entryPath);
                  s->syncFooter();
                }),
            ui::Icon()
                .ref(m_icon)
                .iconSize(16.0)
                .color(ColorRole::TextMuted),
            ui::VStack()
                .spacing(T::Space::None)
                .align(FlexAlign::Stretch)
                .grow(1.0)
                .children(
                    ui::Text()
                        .ref(m_nameLbl)
                        .fontSize(T::Type::BodySm)
                        .color(ColorRole::Text)
                        .elide(TextElide::Middle),
                    ui::Text()
                        .ref(m_subLbl)
                        .fontSize(T::Type::Caption)
                        .color(ColorRole::TextMuted)
                        .elide(TextElide::Middle)
                        .visible(false)),
            ui::Icon(IconId::Lock)
                .ref(m_lockIcon)
                .iconSize(13.0)
                .color(ColorRole::TextSubtle)
                .visible(false),
            ui::Text()
                .ref(m_sizeLbl)
                .fontSize(T::Type::Label)
                .color(ColorRole::TextMuted)
                .align(TextAlign::End),
            m_openBtn);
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
      m_sizeLbl->setText(e.linkNeedsReview ? QStringLiteral("Link (review)") : QStringLiteral("Link"));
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

  // Handle external/cyclic symlink confirmation without killing the ArchiveService.
  if (phase == luciole::ArchivePhase::WaitingLinks) {
    const auto req = service->linkRequest();
    if (req && req->id != lastLinkReqId && win) {
      lastLinkReqId = req->id;
      linkPromptActive = true;
      auto self = shared_from_this();
      const auto reqId = req->id;

      QStringList linkLines;
      constexpr std::size_t kMaxPreviewLinks = 5;
      const std::size_t shown = std::min(req->links.size(), kMaxPreviewLinks);
      for (std::size_t i = 0; i < shown; ++i) {
        const std::size_t idx = req->links[i];
        if (!req->catalog || idx >= req->catalog->entries.size()) continue;
        const auto& entry = req->catalog->entries[idx];
        const QString pathQ = QString::fromUtf8(entry.path.data(), static_cast<qsizetype>(entry.path.size()));
        const QString targetQ = QString::fromUtf8(entry.link.data(), static_cast<qsizetype>(entry.link.size()));
        linkLines.append(QStringLiteral("%1 → %2").arg(pathQ, targetQ));
      }
      if (req->links.size() > kMaxPreviewLinks) {
        linkLines.append(QStringLiteral("+%1 more link(s)").arg(req->links.size() - kMaxPreviewLinks));
      }

      AlertDialogSpec spec;
      spec.icon = IconId::Shield;
      spec.heading = QStringLiteral("Review Symbolic Links — %1").arg(archiveName);
      spec.body = QStringLiteral("These links may point outside the extracted folder or form a loop. "
                                 "Restore them only if you trust the archive. Skipping them still extracts the other files.\n\n%1")
                      .arg(linkLines.join(QLatin1Char('\n')));
      spec.width = 468.0;
      spec.responses = {
          {QStringLiteral("restore"), QStringLiteral("Restore Links"), RowTone::Destructive, false},
          {QStringLiteral("cancel"), QStringLiteral("Cancel"), RowTone::Default, false},
          {QStringLiteral("skip"), QStringLiteral("Skip Links"), RowTone::Suggested, true},
      };
      auto resolvedOnce = std::make_shared<bool>(false);
      spec.onResponse = [self, reqId, resolvedOnce](const QString& id) {
        if (*resolvedOnce) return;
        *resolvedOnce = true;
        self->linkPromptActive = false;
        if (!*self->alive || !self->service) return;
        if (id == QLatin1String("skip")) {
          self->service->resolveLinks(reqId, luciole::ArchiveLinkChoice::Skip);
        } else if (id == QLatin1String("restore")) {
          self->service->resolveLinks(reqId, luciole::ArchiveLinkChoice::Restore);
        } else {
          self->extractingLocally = false;
          self->service->cancel();
        }
        self->presentSheet();
      };
      showAlertDialog(win.data(), spec);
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
  std::weak_ptr<ArchiveBrowserSession> weakSelf = shared_from_this();

  const BadgeHandles badge = makeBadge(QString{}, ColorRole::SurfaceHigh, ColorRole::TextSecondary);
  badge.root->setVisibleInLayout(false);
  badgeRoot = badge.root;
  badgeLbl = badge.label;

  Button* up = makeIconButton(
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
      T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
  up->setEnabled(!currentDir.empty());
  upBtn = up;

  auto* vList = new VirtualList();
  vList->setRowHeight(T::ControlSize::RowDefault);
  vList->setSpacing(T::Space::Xxs);
  vList->setRowFactory([weakSelf](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    return std::make_unique<ArchiveEntryRow>(parent, weakSelf);
  });
  list = vList;

  FlexItem* body = ui::VStack()
      .ref(root)
      .fixedHeight(bodyH)
      .spacing(T::Space::Md)
      .children(
          // 1. Header Summary Card
          ui::VStack()
              .bg(ColorRole::Surface, T::Radius::Card)
              .padding(T::Space::Sm, T::Space::Md)
              .spacing(T::Space::Xs)
              .children(
                  ui::HStack()
                      .align(FlexAlign::Center)
                      .spacing(T::Space::Sm)
                      .children(
                          ui::Icon(IconId::Archive)
                              .iconSize(18.0)
                              .color(ColorRole::TextMuted),
                          ui::Text(archiveName)
                              .font(T::Type::TitleSm, QFont::DemiBold)
                              .color(ColorRole::Text)
                              .elide(TextElide::Middle)
                              .grow(1.0),
                          badge.root),
                  ui::Text(QStringLiteral("Inspecting archive…"))
                      .ref(summaryLbl)
                      .fontSize(T::Type::Label)
                      .color(ColorRole::TextMuted)
                      .elide(TextElide::Right)),
          // 2. Navigation (Up + BreadcrumbBar) & Search Filter
          ui::HStack()
              .align(FlexAlign::Center)
              .spacing(T::Space::Xs)
              .children(
                  up,
                  ui::BreadcrumbBar()
                      .ref(breadcrumbs)
                      .onCrumbClicked([weakSelf](int, const QString& id) {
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
                      })
                      .grow(1.0)),
          ui::SearchField(QStringLiteral("Filter files inside archive…"))
              .ref(searchField)
              .showNavigation(false)
              .also([this](SearchField* sf) {
                if (!searchQuery.isEmpty()) sf->setText(searchQuery);
              })
              .onTextChanged([weakSelf](const QString& text) {
                auto s = weakSelf.lock();
                if (!s || !*s->alive || s->searchQuery == text) return;
                s->searchQuery = text;
                s->rebuildVisibleEntries();
                s->syncUi();
              }),
          // 3. Inline Error / Status Message
          ui::InlineMessage()
              .ref(statusMsg)
              .tone(MessageTone::Danger)
              .visible(false),
          // 4. Main Content Area (Loading / VirtualList / Empty State)
          ui::VStack()
              .bg(ColorRole::SurfaceLow, T::Radius::Card)
              .padding(T::Space::Xs, T::Space::Xs)
              .spacing(T::Space::None)
              .clip(true)
              .grow(1.0)
              .children(
                  ui::VStack()
                      .ref(loadingWrap)
                      .align(FlexAlign::Center)
                      .justify(FlexJustify::Center)
                      .spacing(T::Space::Md)
                      .padding(T::Space::Xl, T::Space::Xl)
                      .grow(1.0)
                      .children(
                          ui::Spinner(24.0)
                              .ref(spinner)
                              .color(ColorRole::TextMuted),
                          ui::Text(QStringLiteral("Reading archive contents…"))
                              .ref(loadingLbl)
                              .fontSize(T::Type::BodySm)
                              .color(ColorRole::TextSecondary),
                          ui::ProgressBar()
                              .ref(progressBar)
                              .barHeight(T::Space::Xs + T::Space::Xxs)
                              .indeterminate(true)
                              .width(240.0)),
                  ui::VStack()
                      .ref(listWrap)
                      .visible(false)
                      .grow(1.0)
                      .children(ui::Child(vList, 1.0)),
                  ui::StatusPage(QStringLiteral("Empty Folder"))
                      .ref(emptyPage)
                      .compact(true)
                      .icon(IconId::Archive, ColorRole::TextMuted)
                      .visible(false)
                      .grow(1.0)),
          // 5. Footer Actions
          ui::HStack()
              .align(FlexAlign::Center)
              .spacing(T::Space::Sm)
              .children(
                  ui::Text()
                      .ref(footerStatusLbl)
                      .fontSize(T::Type::Caption)
                      .color(ColorRole::TextMuted)
                      .elide(TextElide::Right)
                      .grow(1.0),
                  ui::Btn(QStringLiteral("Extract Selected"))
                      .ref(extractSelBtn)
                      .variant(ButtonVariant::Secondary)
                      .font(T::Type::BodySm, QFont::Normal)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .enabled(false)
                      .onClick([weakSelf]() {
                        if (auto s = weakSelf.lock(); s && *s->alive) s->triggerExtract(true);
                      }),
                  ui::Btn(QStringLiteral("Extract All Here"))
                      .ref(extractAllBtn)
                      .icon(IconId::Archive)
                      .iconSize(14.0)
                      .variant(ButtonVariant::Primary)
                      .font(T::Type::BodySm, QFont::DemiBold)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .enabled(false)
                      .onClick([weakSelf]() {
                        if (auto s = weakSelf.lock(); s && *s->alive) s->triggerExtract(false);
                      })));

  rebuildVisibleEntries();
  syncUi();

  auto self = shared_from_this();
  showBottomSheet(win.data(), {
      .title = QStringLiteral("Archive Contents"),
      .content = body,
      .maxWidth = 620.0,
      .maxHeight = 560.0,
      .onDismiss = [self]() {
        if (self->passwordPromptActive || self->linkPromptActive) return;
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
