// Dialogs & sheets: Properties, Volume/Disk Properties, Multi-Item Properties,
// Conflict resolution, Compress, All-Apps Open With picker, Rename/Batch Rename,
// New Folder/Document, and Keyboard Shortcuts sheet.
#include "FilesApp.hpp"
#include "FilesArchiveBrowser.hpp"
#include "FilesDiskUsageSheet.hpp"
#include "FilesPermissionsSheet.hpp"
#include "lerp/kit/UI.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QProcess>
#include <QStandardPaths>
#include <QStorageInfo>

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <utility>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::files {

QString FilesApp::formatFileSystemLabel(const QString& rawFs) {
  const QString low = rawFs.trimmed().toLower();
  if (low.isEmpty()) return {};
  if (low == QLatin1String("btrfs")) return QStringLiteral("Btrfs Filesystem");
  if (low == QLatin1String("ntfs3")) return QStringLiteral("NTFS3 Filesystem");
  if (low == QLatin1String("ntfs") || low == QLatin1String("fuseblk")) return QStringLiteral("NTFS Filesystem");
  if (low == QLatin1String("vfat") || low == QLatin1String("fat32") || low == QLatin1String("msdos")) {
    return QStringLiteral("FAT32 Filesystem");
  }
  if (low == QLatin1String("exfat")) return QStringLiteral("exFAT Filesystem");
  if (low == QLatin1String("ext4")) return QStringLiteral("Ext4 Filesystem");
  if (low == QLatin1String("ext3")) return QStringLiteral("Ext3 Filesystem");
  if (low == QLatin1String("ext2")) return QStringLiteral("Ext2 Filesystem");
  if (low == QLatin1String("xfs")) return QStringLiteral("XFS Filesystem");
  if (low == QLatin1String("zfs")) return QStringLiteral("ZFS Filesystem");
  if (low == QLatin1String("f2fs")) return QStringLiteral("F2FS Filesystem");
  if (low == QLatin1String("tmpfs")) return QStringLiteral("Temporary Filesystem");
  if (low == QLatin1String("iso9660") || low == QLatin1String("udf")) return QStringLiteral("Optical Disc Filesystem");
  if (low.contains(QLatin1String("sshfs")) || low.contains(QLatin1String("sftp"))) return QStringLiteral("SFTP Network Volume");
  if (low.contains(QLatin1String("cifs")) || low.contains(QLatin1String("smb"))) return QStringLiteral("SMB Network Share");
  QString titled = rawFs.trimmed();
  titled[0] = titled[0].toUpper();
  return titled + QStringLiteral(" Filesystem");
}

QString FilesApp::formatPermsRwx(QFileDevice::Permissions p) {
  QString s;
  s.reserve(9);
  s += (p & QFileDevice::ReadOwner) ? QLatin1Char('r') : QLatin1Char('-');
  s += (p & QFileDevice::WriteOwner) ? QLatin1Char('w') : QLatin1Char('-');
  s += (p & QFileDevice::ExeOwner) ? QLatin1Char('x') : QLatin1Char('-');
  s += (p & QFileDevice::ReadGroup) ? QLatin1Char('r') : QLatin1Char('-');
  s += (p & QFileDevice::WriteGroup) ? QLatin1Char('w') : QLatin1Char('-');
  s += (p & QFileDevice::ExeGroup) ? QLatin1Char('x') : QLatin1Char('-');
  s += (p & QFileDevice::ReadOther) ? QLatin1Char('r') : QLatin1Char('-');
  s += (p & QFileDevice::WriteOther) ? QLatin1Char('w') : QLatin1Char('-');
  s += (p & QFileDevice::ExeOther) ? QLatin1Char('x') : QLatin1Char('-');
  return s;
}

QString FilesApp::formatAccessSummary(QFileDevice::Permissions p, bool readOnly) {
  if (readOnly) return QStringLiteral("Read-Only");
  if ((p & QFileDevice::ReadOwner) && (p & QFileDevice::WriteOwner)) return QStringLiteral("Read & Write");
  if (p & QFileDevice::ReadOwner) return QStringLiteral("Read-Only");
  return QStringLiteral("Restricted");
}

QString FilesApp::formatFriendlyDateTime(const QDateTime& dt) {
  if (!dt.isValid()) return {};
  return dt.toString(QStringLiteral("MMM d, yyyy, h:mm AP"));
}

FlexItem* FilesApp::makePropsHero(const QImage& heroImg, IconId fallbackIcon,
                                  const QString& title, const QString& subtitle) {
  ImageView* img = nullptr;
  if (!heroImg.isNull()) {
    img = new ImageView();
    img->setFit(ImageFit::Contain);
    img->setFixedSize(64.0, 64.0);
    img->setImage(heroImg);
  }

  return ui::VStack()
      .align(FlexAlign::Center)
      .spacing(T::Space::Xs)
      .padding(T::Space::None, T::Space::Sm)
      .children(
          ui::When(img != nullptr, [img]() { return ui::Child(img); }),
          ui::When(img == nullptr, [fallbackIcon]() {
            return ui::HStack()
                .fixedSize(56.0, 56.0)
                .bg(ColorRole::Surface, T::Radius::Card)
                .align(FlexAlign::Center)
                .justify(FlexJustify::Center)
                .children(
                    ui::Icon(fallbackIcon)
                        .iconSize(28.0)
                        .color(ColorRole::TextMuted));
          }),
          ui::Text(title)
              .font(T::Type::TitleLg, QFont::Bold)
              .color(ColorRole::Text)
              .align(TextAlign::Center)
              .elide(TextElide::Middle),
          ui::When(!subtitle.isEmpty(), [&subtitle]() {
            return ui::Text(subtitle)
                .fontSize(T::Type::BodySm)
                .color(ColorRole::TextMuted)
                .align(TextAlign::Center)
                .elide(TextElide::Right);
          }));
}

ActionRow* FilesApp::addPropsRow(PreferencesGroup* group, const QString& title, const QString& value,
                                 QQuickItem* suffix) {
  if (value.isEmpty()) return nullptr;
  ActionRow* row = ui::Row(title)
      .subtitle(value)
      .suffix(suffix);
  group->addRow(row);
  return row;
}

FlexItem* FilesApp::buildStorageUsageCard(std::int64_t bytesTotal, std::int64_t bytesUsed, std::int64_t bytesFree,
                                          const QString& cleanBlockDev) {
  const double pct = bytesTotal > 0 ? std::clamp(static_cast<double>(bytesUsed) / static_cast<double>(bytesTotal), 0.0, 1.0) : 0.0;
  const int pctInt = static_cast<int>(std::lround(pct * 100.0));
  const ColorRole barRole = (pct >= 0.85) ? ColorRole::Danger : ColorRole::Accent;

  auto makeDotChip = [](ColorRole dotRole, const QString& text, ColorRole textRole) -> ui::Child {
    return ui::HStack()
        .align(FlexAlign::Center)
        .spacing(T::Space::Xs + T::Space::Xxs)
        .children(
            ui::HStack()
                .fixedSize(T::Space::Sm, T::Space::Sm)
                .bg(dotRole, T::Radius::Pill),
            ui::Text(text)
                .fontSize(T::Type::Label)
                .color(textRole));
  };

  const QString gnomeDisks = QStandardPaths::findExecutable(QStringLiteral("gnome-disks"));
  return ui::VStack()
      .bg(ColorRole::Surface, T::Radius::Card)
      .padding(T::Space::Md, T::Space::Lg)
      .spacing(T::Space::Sm + T::Space::Xxs)
      .children(
          ui::ProgressBar(pct)
              .barHeight(T::Space::Sm)
              .color(barRole),
          ui::HStack()
              .align(FlexAlign::Center)
              .justify(FlexJustify::Center)
              .spacing(T::Space::Md)
              .children(
                  ui::Text(lerp::files::formatBytes(bytesTotal) + QStringLiteral(" total"))
                      .fontSize(T::Type::Label)
                      .color(ColorRole::TextMuted),
                  makeDotChip(barRole,
                              QStringLiteral("%1 used (%2%)").arg(lerp::files::formatBytes(bytesUsed)).arg(pctInt),
                              ColorRole::TextSecondary),
                  makeDotChip(ColorRole::SurfaceHighest,
                              lerp::files::formatBytes(bytesFree) + QStringLiteral(" free"),
                              ColorRole::TextMuted)),
          ui::When(!gnomeDisks.isEmpty(), [this, gnomeDisks, cleanBlockDev]() {
            return ui::Btn(QStringLiteral("Open in Disks"))
                .icon(IconId::HardDrive)
                .iconSize(14.0)
                .variant(ButtonVariant::Ghost)
                .font(T::Type::BodySm, QFont::DemiBold)
                .controlHeight(T::ControlSize::RowCompact)
                .radius(T::Radius::Md)
                .onClick([this, gnomeDisks, cleanBlockDev]() {
                  m_win->hideOverlay();
                  QStringList args;
                  if (cleanBlockDev.startsWith(QLatin1String("/dev/"))) {
                    args << QStringLiteral("--block-device") << cleanBlockDev;
                  }
                  QProcess::startDetached(gnomeDisks, args);
                });
          }));
}

void FilesApp::showDriveProperties(const DriveInfo& d) {
  const QString nameQ = QString::fromStdString(d.name);
  const QString mountQ = QString::fromStdString(d.mountPath);
  const bool isRoot = (mountQ == QLatin1String("/"));

  QStorageInfo storage;
  if (d.mounted && !mountQ.isEmpty()) {
    storage = QStorageInfo(mountQ);
    storage.refresh();
  }

  QString fsRaw = storage.isValid() ? QString::fromUtf8(storage.fileSystemType()).trimmed() : QString();
  QString devNode = QString::fromStdString(d.unixDevice).trimmed();
  if (devNode.isEmpty() && storage.isValid()) {
    devNode = QString::fromUtf8(storage.device()).trimmed();
  }
  QString cleanDev = devNode;
  if (const int br = cleanDev.indexOf(QLatin1Char('[')); br > 0) {
    cleanDev = cleanDev.left(br);
  }

  std::int64_t bytesTotal = d.bytesTotal;
  std::int64_t bytesFree = std::max<std::int64_t>(0, d.bytesTotal - d.bytesUsed);
  if (storage.isValid() && storage.bytesTotal() > 0) {
    bytesTotal = storage.bytesTotal();
    bytesFree = std::max<std::int64_t>(0, storage.bytesAvailable());
  }
  const std::int64_t bytesUsed = std::max<std::int64_t>(0, bytesTotal - bytesFree);
  const bool readOnly = storage.isValid() ? storage.isReadOnly() : false;

  const QString subtitle = d.mounted
      ? (!fsRaw.isEmpty() ? formatFileSystemLabel(fsRaw)
                          : (d.removable ? QStringLiteral("Removable Volume") : QStringLiteral("Storage Volume")))
      : QStringLiteral("Unmounted Volume");

  const QString heroIconName = isRoot
      ? QStringLiteral("drive-harddisk-root")
      : (d.removable ? QStringLiteral("drive-removable-media-usb") : QStringLiteral("drive-harddisk"));
  const QImage heroImg = IconThemeCache::instance().iconFor(
      false, {}, heroIconName, QStringLiteral("drive-harddisk"), 128);

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Md)
      .children(makePropsHero(heroImg, IconId::HardDrive, nameQ, subtitle));

  // 1. Storage Usage Card (or Mount Prompt if unmounted)
  if (d.mounted && bytesTotal > 0) {
    body->addChild(buildStorageUsageCard(bytesTotal, bytesUsed, bytesFree, cleanDev), 0.0);
  } else if (!d.mounted) {
    PreferencesGroup* unmountedGrp = ui::PreferencesGroup();
    addPropsRow(unmountedGrp, QStringLiteral("Status"), QStringLiteral("This volume is not currently mounted."));
    if (d.canMount) {
      const std::string volId = d.id;
      unmountedGrp->addRow(
          ui::ButtonRow(QStringLiteral("Mount Volume"))
              .startIcon(IconId::HardDrive)
              .tone(RowTone::Suggested)
              .onActivated([this, volId, nameQ]() {
                m_win->hideOverlay();
                mountAndOpenDrive(volId, nameQ);
              }));
    }
    body->addChild(unmountedGrp, 0.0);
  }

  // 2. Location & Device Group
  PreferencesGroup* locGrp = ui::PreferencesGroup();
  if (d.mounted && !mountQ.isEmpty()) {
    auto* openBtn = makeIconButton(IconId::Folder, [this, mountQ]() {
      m_win->hideOverlay();
      navigateTo(mountQ, true);
    }, T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
    addPropsRow(locGrp, QStringLiteral("Mounted On"), mountQ, openBtn);
  }
  if (!devNode.isEmpty()) addPropsRow(locGrp, QStringLiteral("Device"), devNode);
  if (!fsRaw.isEmpty()) {
    addPropsRow(locGrp, QStringLiteral("File System"),
                readOnly ? (fsRaw + QStringLiteral(" (Read-Only)")) : fsRaw);
  }
  if (d.mounted && !isRoot && !mountQ.isEmpty()) {
    const QString parentDir = QFileInfo(mountQ).absolutePath();
    if (!parentDir.isEmpty() && parentDir != mountQ) {
      auto* openParentBtn = makeIconButton(IconId::Folder, [this, parentDir]() {
        m_win->hideOverlay();
        navigateTo(parentDir, true);
      }, T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
      addPropsRow(locGrp, QStringLiteral("Parent Folder"), parentDir, openParentBtn);
    }
  }
  if (locGrp->rowCount() > 0) body->addChild(locGrp, 0.0);
  else delete locGrp;

  // 3. Timestamps & Permissions Groups (when mounted)
  if (d.mounted && !mountQ.isEmpty()) {
    const QFileInfo fi(mountQ);
    if (fi.exists()) {
      PreferencesGroup* timeGrp = ui::PreferencesGroup();
      addPropsRow(timeGrp, QStringLiteral("Modified"), formatFriendlyDateTime(fi.lastModified()));
      addPropsRow(timeGrp, QStringLiteral("Created"), formatFriendlyDateTime(fi.birthTime()));
      addPropsRow(timeGrp, QStringLiteral("Accessed"), formatFriendlyDateTime(fi.lastRead()));
      if (timeGrp->rowCount() > 0) body->addChild(timeGrp, 0.0);
      else delete timeGrp;

      PreferencesGroup* permGrp = ui::PreferencesGroup();
      const QString accessText = QStringLiteral("%1  ·  %2")
          .arg(formatAccessSummary(fi.permissions(), readOnly), formatPermsRwx(fi.permissions()));
      addPropsRow(permGrp, QStringLiteral("Permissions"), accessText);
      body->addChild(permGrp, 0.0);
    }
  }

  showBottomSheet(m_win, {
      .title = QStringLiteral("Volume Properties"),
      .content = body,
      .maxWidth = 468.0,
      .maxHeight = 560.0,
      .onDismiss = {},
  });
}

void FilesApp::showMultiProperties(int totalCount, const QString& summary, const QString& location,
                                   const QString& sizeDisplay) {
  PreferencesGroup* infoGrp = ui::PreferencesGroup();
  addPropsRow(infoGrp, QStringLiteral("Total Size"), sizeDisplay);
  if (!location.isEmpty()) addPropsRow(infoGrp, QStringLiteral("Location"), location);

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Md)
      .children(
          makePropsHero({}, IconId::Layers,
                        QStringLiteral("%1 Items Selected").arg(totalCount), summary),
          infoGrp);

  showBottomSheet(m_win, {
      .title = QStringLiteral("Properties"),
      .content = body,
      .maxWidth = 440.0,
      .maxHeight = 420.0,
      .onDismiss = {},
  });
}

void FilesApp::showPropertiesSelected() {
  const std::vector<QString> sel = selectedPaths();
  if (sel.size() > 1) {
    int folders = 0;
    int files = 0;
    std::int64_t totalBytes = 0;
    for (const QString& p : sel) {
      if (const auto* e = findEntryByPath(p)) {
        if (e->isDir) ++folders;
        else ++files;
        if (e->sizeBytes > 0) totalBytes += e->sizeBytes;
      }
    }
    QString summary;
    if (folders > 0 && files > 0) summary = QStringLiteral("%1 folders, %2 files").arg(folders).arg(files);
    else if (folders > 0) summary = QStringLiteral("%1 folders").arg(folders);
    else summary = QStringLiteral("%1 files").arg(files);
    showMultiProperties(static_cast<int>(sel.size()), summary,
                        m_currentDir, totalBytes > 0 ? lerp::files::formatBytes(totalBytes) : QStringLiteral("—"));
    return;
  }
  if (const auto* e = findSelectedEntry()) {
    showPropertiesForPath(e->path, e->typeText, e->mimeType,
                          e->isDir ? e->sizeText : QStringLiteral("%1 (%2 bytes)").arg(e->sizeText).arg(e->sizeBytes));
  } else if (!m_currentDir.isEmpty() && m_currentDir != recentVirtualPath()) {
    showPropertiesForPath(m_currentDir, QStringLiteral("Folder"), QStringLiteral("inode/directory"),
                          QStringLiteral("%1 items").arg(m_entries.size()));
  }
}

void FilesApp::showPropertiesForPath(const QString& path, const QString& typeText, const QString& mimeType,
                                     const QString& sizeDisplay) {
  const QFileInfo fi(path);
  if (!fi.exists() && !fi.isSymLink()) return;

  // If this path is a mounted volume root, show Volume Properties.
  const QString cleanPath = QDir::cleanPath(path);
  if (fi.isDir()) {
    for (const auto& d : m_drives) {
      if (d.mounted && !d.mountPath.empty() && QDir::cleanPath(QString::fromStdString(d.mountPath)) == cleanPath) {
        showDriveProperties(d);
        return;
      }
    }
    QStorageInfo st(cleanPath);
    if (st.isValid() && QDir::cleanPath(st.rootPath()) == cleanPath) {
      DriveInfo synth;
      synth.id = cleanPath.toStdString();
      synth.name = (cleanPath == QLatin1String("/")) ? std::string("File System") : fi.fileName().toStdString();
      synth.mountPath = cleanPath.toStdString();
      synth.unixDevice = QString::fromUtf8(st.device()).toStdString();
      synth.mounted = true;
      synth.bytesTotal = st.bytesTotal();
      synth.bytesUsed = std::max<std::int64_t>(0, st.bytesTotal() - st.bytesAvailable());
      showDriveProperties(synth);
      return;
    }
  }

  const QMimeType mt = QMimeDatabase().mimeTypeForFile(fi);
  const QImage heroImg = IconThemeCache::instance().iconFor(
      fi.isDir(), cleanPath, mt.iconName(), mt.genericIconName(), 128);
  const QString title = fi.fileName().isEmpty() ? cleanPath : fi.fileName();
  const QString subtitle = !mimeType.isEmpty()
      ? QStringLiteral("%1  ·  %2").arg(typeText, mimeType)
      : typeText;

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Md)
      .children(makePropsHero(heroImg, fi.isDir() ? IconId::Folder : IconId::FileText, title, subtitle));

  // 1. Details Group
  PreferencesGroup* infoGrp = ui::PreferencesGroup();
  if (!sizeDisplay.isEmpty()) addPropsRow(infoGrp, QStringLiteral("Size"), sizeDisplay);
  const QString parentDir = fi.absolutePath();
  if (!parentDir.isEmpty()) {
    auto* openLocBtn = makeIconButton(IconId::Folder, [this, parentDir]() {
      m_win->hideOverlay();
      navigateTo(parentDir, true);
    }, T::ControlSize::Sm, 15.0, ButtonVariant::Ghost);
    addPropsRow(infoGrp, QStringLiteral("Parent Folder"), parentDir, openLocBtn);
  }
  if (fi.isSymLink()) addPropsRow(infoGrp, QStringLiteral("Link Target"), fi.symLinkTarget());
  if (const auto* selEntry = findSelectedEntry(); selEntry && selEntry->path == path && !selEntry->origPath.isEmpty() && isTrashDir()) {
    addPropsRow(infoGrp, QStringLiteral("Original Location"), selEntry->origPath);
  }
  if (infoGrp->rowCount() > 0) body->addChild(infoGrp, 0.0);
  else delete infoGrp;

  // 2. Timestamps Group
  PreferencesGroup* timeGrp = ui::PreferencesGroup();
  addPropsRow(timeGrp, QStringLiteral("Modified"), formatFriendlyDateTime(fi.lastModified()));
  addPropsRow(timeGrp, QStringLiteral("Created"), formatFriendlyDateTime(fi.birthTime()));
  addPropsRow(timeGrp, QStringLiteral("Accessed"), formatFriendlyDateTime(fi.lastRead()));
  if (timeGrp->rowCount() > 0) body->addChild(timeGrp, 0.0);
  else delete timeGrp;

  // 3. Permissions & Ownership Group
  PreferencesGroup* permGrp = ui::PreferencesGroup();
  if (!fi.owner().isEmpty() || !fi.group().isEmpty()) {
    addPropsRow(permGrp, QStringLiteral("Owner"), fi.owner() + QLatin1Char(':') + fi.group());
  }
  ActionRow* permRow = addPropsRow(
      permGrp, QStringLiteral("Permissions"),
      QStringLiteral("%1  ·  %2").arg(formatAccessSummary(fi.permissions()), formatPermsRwx(fi.permissions())));

  if (fi.exists() && fi.isFile() && !fi.isSymLink()) {
    QPointer<ActionRow> safePermRow(permRow);
    QPointer<SwitchRow> safeExecRow;
    SwitchRow* execRow = ui::SwitchRow(QStringLiteral("Executable as Program"))
        .ref(safeExecRow)
        .checked(fi.isExecutable())
        .onToggled([this, path, safePermRow, safeExecRow](bool on) {
          if (!m_engine) return;
          m_engine->setExecutableBit(path, on, [this, path, on, safePermRow, safeExecRow](bool ok, QString err) {
            if (ok) {
              const auto np = QFileInfo(path).permissions();
              if (auto* rawPerm = safePermRow.data()) {
                rawPerm->setSubtitle(QStringLiteral("%1  ·  %2").arg(formatAccessSummary(np), formatPermsRwx(np)));
              }
              reloadDir();
            } else {
              if (auto* rawExec = safeExecRow.data()) rawExec->setChecked(!on);
              m_win->showToast(err.isEmpty() ? QStringLiteral("Could not change permissions") : err,
                               ToastTone::Danger, 2800);
            }
          });
        });
    permGrp->addRow(execRow);
  }
  if (!isRemoteLocation(path) && !isVirtualDir(path)) {
    permGrp->addRow(
        ui::Row(QStringLiteral("Permissions & Access Control Lists"))
            .subtitle(QStringLiteral("Edit Owner, Group, Others, recursive mode, and POSIX ACLs"))
            .activatable(true)
            .onActivated([this, path]() {
              m_win->hideOverlay();
              showPermissionsAndAclSheet(m_win, {FileEngine::makeNativeEntry(path)}, [this]() { reloadDir(); });
            }));
  }
  body->addChild(permGrp, 0.0);

  showBottomSheet(m_win, {
      .title = QStringLiteral("Properties"),
      .content = body,
      .maxWidth = 468.0,
      .maxHeight = 560.0,
      .onDismiss = {},
  });
}

void FilesApp::showEngineConflictDialog(
    const luciole::TransferConflict& conflict, bool allowReplace,
    std::function<void(luciole::TransferConflictChoice, bool applyAll)> onResolved) {
  const bool canMerge = conflict.canMerge && allowReplace;
  const bool dstIsDir = conflict.destinationDirectory;
  const bool srcIsDir = conflict.sourceDirectory;
  const QString itemName = QString::fromStdString(conflict.name);
  const QString destParent = conflict.destination.parent()
      ? lerp::files::formatFolderTitle(FileEngine::localPathFromLocation(*conflict.destination.parent()))
      : QString();

  auto fmtFact = [](bool isDir, const std::optional<std::uint64_t>& sz, const std::optional<std::uint64_t>& mod) {
    QString out = isDir ? QStringLiteral("Folder")
                        : (sz ? lerp::files::formatBytes(static_cast<qint64>(*sz)) : QStringLiteral("File"));
    if (mod && *mod > 0) {
      out += QStringLiteral(" · ") + lerp::files::formatModified(QDateTime::fromSecsSinceEpoch(static_cast<qint64>(*mod)));
    }
    return out;
  };

  auto applyAllState = std::make_shared<bool>(false);
  QQuickItem* extra = nullptr;
  if (conflict.canApplyToAll) {
    extra = ui::Check(conflict.scopeLabel.empty()
                          ? QStringLiteral("Apply this action to all remaining conflicts")
                          : QStringLiteral("Apply to all conflicts in %1").arg(QString::fromStdString(conflict.scopeLabel)))
        .checked(false)
        .onToggled([applyAllState](bool on) { *applyAllState = on; });
  }

  AlertDialogSpec spec;
  spec.icon = dstIsDir ? IconId::Folder : IconId::FileText;
  if (!allowReplace) {
    spec.heading = QStringLiteral("Destination “%1” Already Exists").arg(itemName);
  } else if (canMerge) {
    spec.heading = QStringLiteral("Merge folder “%1”?").arg(itemName);
  } else if (dstIsDir) {
    spec.heading = QStringLiteral("Replace folder “%1”?").arg(itemName);
  } else {
    spec.heading = QStringLiteral("Replace file “%1”?").arg(itemName);
  }
  spec.body = QStringLiteral("An item with the same name already exists in “%1”.\n"
                             "Existing: %2\nIncoming: %3")
                  .arg(destParent,
                       fmtFact(dstIsDir, conflict.destinationSize, conflict.destinationModified),
                       fmtFact(srcIsDir, conflict.sourceSize, conflict.sourceModified));
  if (!allowReplace) {
    spec.body += QStringLiteral("\nKeep Both creates a separate numbered folder so existing files stay untouched.");
  } else if (dstIsDir && !canMerge) {
    spec.body += QStringLiteral("\nReplacing a folder removes its existing contents.");
  }
  spec.extraChild = extra;
  spec.width = 456.0;
  spec.responses = {
      {QStringLiteral("cancel"), QStringLiteral("Cancel"), RowTone::Default, false},
      {QStringLiteral("skip"), QStringLiteral("Skip"), RowTone::Default, false},
      {QStringLiteral("keep"), QStringLiteral("Keep Both"),
       !allowReplace ? RowTone::Suggested : RowTone::Default, !allowReplace},
  };
  if (canMerge) {
    spec.responses.push_back({QStringLiteral("merge"), QStringLiteral("Merge"), RowTone::Suggested, true});
    spec.responses.push_back({QStringLiteral("replace"), QStringLiteral("Replace"), RowTone::Destructive, false});
  } else if (allowReplace) {
    spec.responses.push_back({QStringLiteral("replace"), QStringLiteral("Replace"), RowTone::Destructive, true});
  }

  auto resolvedOnce = std::make_shared<bool>(false);
  spec.onResponse = [applyAllState, resolvedOnce, onResolved = std::move(onResolved)](const QString& id) {
    if (*resolvedOnce) return;
    *resolvedOnce = true;
    auto ch = luciole::TransferConflictChoice::Cancel;
    if (id == QLatin1String("skip")) ch = luciole::TransferConflictChoice::Skip;
    else if (id == QLatin1String("keep")) ch = luciole::TransferConflictChoice::KeepBoth;
    else if (id == QLatin1String("merge")) ch = luciole::TransferConflictChoice::Merge;
    else if (id == QLatin1String("replace")) ch = luciole::TransferConflictChoice::Replace;
    onResolved(ch, *applyAllState);
  };
  showAlertDialog(m_win, spec);
}

void FilesApp::showArchivePasswordDialog(const luciole::ArchivePasswordRequest& req,
                                         std::function<void(std::optional<QString>)> onResolved) {
  auto resolvedOnce = std::make_shared<bool>(false);
  const QString name = QFileInfo(FileEngine::localPathFromLocation(req.source)).fileName();
  InputDialogSpec spec;
  spec.title = req.retry ? QStringLiteral("Wrong Password — %1").arg(name)
                         : QStringLiteral("Password Required — %1").arg(name);
  spec.placeholder = QStringLiteral("Enter archive password…");
  spec.confirmLabel = QStringLiteral("Unlock");
  spec.onAccept = [resolvedOnce, onResolved](const QString& pwd) {
    if (*resolvedOnce) return;
    *resolvedOnce = true;
    onResolved(pwd);
  };
  spec.onCancel = [resolvedOnce, onResolved]() {
    if (*resolvedOnce) return;
    *resolvedOnce = true;
    onResolved(std::nullopt);
  };
  showInputDialog(m_win, spec);
}

void FilesApp::showArchiveLinkReviewDialog(const std::shared_ptr<const luciole::ArchiveLinkRequest>& req,
                                           std::function<void(std::optional<luciole::ArchiveLinkChoice>)> onResolved) {
  if (!req || !req->catalog || req->links.empty()) {
    onResolved(std::nullopt);
    return;
  }
  const QString archiveName = QFileInfo(FileEngine::localPathFromLocation(req->catalog->source)).fileName();
  QStringList linkLines;
  constexpr std::size_t kMaxPreviewLinks = 5;
  const std::size_t shown = std::min(req->links.size(), kMaxPreviewLinks);
  for (std::size_t i = 0; i < shown; ++i) {
    const std::size_t idx = req->links[i];
    if (idx >= req->catalog->entries.size()) continue;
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
  spec.onResponse = [resolvedOnce, onResolved = std::move(onResolved)](const QString& id) {
    if (*resolvedOnce) return;
    *resolvedOnce = true;
    if (id == QLatin1String("skip")) onResolved(luciole::ArchiveLinkChoice::Skip);
    else if (id == QLatin1String("restore")) onResolved(luciole::ArchiveLinkChoice::Restore);
    else onResolved(std::nullopt);
  };
  showAlertDialog(m_win, spec);
}

void FilesApp::showMountPromptDialog(const MountPromptView& prompt,
                                     std::function<void(std::optional<MountAnswerInput>)> onResolved) {
  auto resolvedOnce = std::make_shared<bool>(false);
  auto finish = [resolvedOnce, onResolved = std::move(onResolved)](std::optional<MountAnswerInput> ans) {
    if (*resolvedOnce) return;
    *resolvedOnce = true;
    onResolved(std::move(ans));
  };

  if (!prompt.isPassword && !prompt.choices.isEmpty()) {
    AlertDialogSpec spec;
    spec.icon = IconId::Globe;
    spec.heading = QStringLiteral("Authentication Required");
    spec.body = prompt.message;
    spec.width = 440.0;
    for (int i = 0; i < prompt.choices.size(); ++i) {
      spec.responses.push_back({QString::number(i), prompt.choices[i],
                                i == 0 ? RowTone::Suggested : RowTone::Default, i == 0});
    }
    spec.onResponse = [finish](const QString& id) {
      bool ok = false;
      const int idx = id.toInt(&ok);
      if (ok) {
        MountAnswerInput ans;
        ans.choiceIndex = idx;
        finish(std::move(ans));
      } else {
        finish(std::nullopt);
      }
    };
    showAlertDialog(m_win, spec);
    return;
  }

  TextField* userField = nullptr;
  TextField* domainField = nullptr;
  TextField* passField = nullptr;

  FormLayout* form = ui::FormLayout().labelWidth(88.0);
  if (prompt.needUsername) {
    form->addRow(
        QStringLiteral("Username"),
        ui::Input(QStringLiteral("Username"))
            .ref(userField)
            .text(prompt.user)
            .controlHeight(T::ControlSize::Md),
        1.0);
  }
  if (prompt.needDomain) {
    form->addRow(
        QStringLiteral("Domain"),
        ui::Input(QStringLiteral("Workgroup / Domain"))
            .ref(domainField)
            .text(prompt.domain)
            .controlHeight(T::ControlSize::Md),
        1.0);
  }
  if (prompt.needPassword) {
    form->addRow(
        QStringLiteral("Password"),
        ui::Input(QStringLiteral("Password"))
            .ref(passField)
            .controlHeight(T::ControlSize::Md),
        1.0);
  }

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Md)
      .children(
          ui::Text(prompt.message.isEmpty() ? QStringLiteral("Enter credentials to connect.") : prompt.message)
              .fontSize(T::Type::BodySm)
              .color(ColorRole::TextSecondary)
              .wrap(true),
          form,
          ui::HStack()
              .spacing(T::Space::Sm)
              .justify(FlexJustify::End)
              .children(
                  ui::When(prompt.allowAnonymous, [this, finish]() {
                    return ui::Btn(QStringLiteral("Connect Anonymously"))
                        .variant(ButtonVariant::Subtle)
                        .controlHeight(T::ControlSize::Md)
                        .radius(T::Radius::Md)
                        .onClick([this, finish]() {
                          m_win->hideOverlay();
                          MountAnswerInput ans;
                          ans.anonymous = true;
                          finish(std::move(ans));
                        });
                  }),
                  ui::Btn(QStringLiteral("Cancel"))
                      .variant(ButtonVariant::Ghost)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .onClick([this, finish]() {
                        m_win->hideOverlay();
                        finish(std::nullopt);
                      }),
                  ui::Btn(QStringLiteral("Connect"))
                      .variant(ButtonVariant::Primary)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .onClick([this, finish, userField, domainField, passField]() {
                        MountAnswerInput ans;
                        if (userField) ans.user = userField->text();
                        if (domainField) ans.domain = domainField->text();
                        if (passField) ans.password = passField->text();
                        m_win->hideOverlay();
                        finish(std::move(ans));
                      })));

  showBottomSheet(m_win, {
      .title = QStringLiteral("Authentication Required"),
      .content = body,
      .maxWidth = 440.0,
      .maxHeight = 360.0,
      .onDismiss = [finish]() { finish(std::nullopt); },
  });
  if (passField && (!userField || !userField->text().isEmpty())) passField->focusInput();
  else if (userField) userField->focusInput();
}

void FilesApp::promptConnectToServer() {
  InputDialogSpec spec;
  spec.title = QStringLiteral("Connect to Server");
  spec.placeholder = QStringLiteral("smb://server/share · sftp://user@host · davs://… · admin:///");
  spec.confirmLabel = QStringLiteral("Connect");
  spec.validate = [](const QString& raw) -> QString {
    const QString t = raw.trimmed();
    if (t.isEmpty() || !FileEngine::isUriLocation(t)) {
      return QStringLiteral("Enter a server URI (e.g. smb://host/share, sftp://user@host, davs://…).");
    }
    return {};
  };
  spec.onAccept = [this](const QString& raw) {
    mountEngineLocationAndOpen(raw.trimmed());
  };
  showInputDialog(m_win, spec);
}

void FilesApp::openOperationsSheet() {
  if (!m_engine) return;
  QPointer<FlexItem> safeList;
  QPointer<Label> safeCount;
  QPointer<Button> safeClear;

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Md)
      .children(
          ui::HStack()
              .align(FlexAlign::Center)
              .spacing(T::Space::Sm)
              .children(
                  ui::Text()
                      .ref(safeCount)
                      .fontSize(T::Type::BodySm)
                      .color(ColorRole::TextMuted)
                      .grow(1.0),
                  ui::Btn(QStringLiteral("Clear Finished"))
                      .ref(safeClear)
                      .variant(ButtonVariant::Ghost)
                      .controlHeight(T::ControlSize::Sm)
                      .radius(T::Radius::Md)
                      .onClick([this]() {
                        if (m_engine) m_engine->clearFinishedJobs();
                      })),
          ui::Scroll()
              .height(340.0)
              .grow(1.0)
              .children(
                  ui::VStack()
                      .ref(safeList)
                      .spacing(T::Space::Sm)));

  auto rebuild = [this, safeList, safeCount, safeClear]() {
    auto* rawList = safeList.data();
    if (!rawList || !m_engine) return;
    rawList->clearChildren();
    const auto jobs = m_engine->jobActivities();
    const int activeN = m_engine->activeJobCount();
    if (auto* rawCount = safeCount.data()) {
      rawCount->setText(jobs.empty()
                            ? QStringLiteral("No recent file operations")
                            : (activeN > 0 ? QStringLiteral("%1 active · %2 total").arg(activeN).arg(jobs.size())
                                           : QStringLiteral("%1 completed operation(s)").arg(jobs.size())));
    }
    if (auto* rawClear = safeClear.data()) {
      rawClear->setEnabled(static_cast<int>(jobs.size()) > activeN);
    }

    if (jobs.empty()) {
      rawList->addChild(makeEmptyState({
          .icon = IconId::CircleCheck,
          .title = QStringLiteral("All Caught Up"),
          .subtitle = QStringLiteral("File copies, moves, extractions, and deletions appear here."),
          .ctaLabel = {},
          .onCta = {},
      }), 0.0);
    } else {
      for (const auto& j : jobs) {
        FlexItem* card = ui::VStack()
            .bg(ColorRole::Surface, T::Radius::Card)
            .padding(T::Space::Sm + T::Space::Xxs, T::Space::Md)
            .spacing(T::Space::Xs)
            .children(
                ui::HStack()
                    .align(FlexAlign::Center)
                    .spacing(T::Space::Sm)
                    .children(
                        ui::Text(j.title)
                            .font(T::Type::BodySm, QFont::DemiBold)
                            .color(j.failed ? ColorRole::Danger : ColorRole::Text)
                            .elide(TextElide::Right)
                            .grow(1.0),
                        ui::When(j.active && j.pausable, [this, &j]() {
                          return makeIconButton(j.paused ? IconId::Play : IconId::Pause,
                                                [this, id = j.id]() { if (m_engine) m_engine->togglePauseJob(id); },
                                                T::ControlSize::Xs, 12.0, ButtonVariant::Ghost);
                        }),
                        ui::When(j.active && j.cancellable, [this, &j]() {
                          return makeIconButton(IconId::X,
                                                [this, id = j.id]() { if (m_engine) m_engine->cancelJob(id); },
                                                T::ControlSize::Xs, 12.0, ButtonVariant::Ghost);
                        }),
                        ui::When(!j.active && j.retryable, [this, &j]() {
                          return ui::Btn(QStringLiteral("Retry Failed"))
                              .variant(ButtonVariant::Subtle)
                              .controlHeight(T::ControlSize::Xs)
                              .radius(T::Radius::Md)
                              .onClick([this, id = j.id]() { if (m_engine) m_engine->retryFailedJob(id); });
                        }),
                        ui::When(!j.report.isEmpty(), [this, &j]() {
                          return ui::Btn(QStringLiteral("Report"))
                              .variant(ButtonVariant::Ghost)
                              .controlHeight(T::ControlSize::Xs)
                              .radius(T::Radius::Md)
                              .onClick([this, title = j.title, report = j.report]() {
                                AlertDialogSpec as;
                                as.icon = IconId::Info;
                                as.heading = title;
                                as.body = report;
                                as.width = 480.0;
                                as.responses = {{QStringLiteral("close"), QStringLiteral("Close"), RowTone::Suggested, true}};
                                showAlertDialog(m_win, as);
                              });
                        })),
                ui::When(!j.detail.isEmpty(), [&j]() {
                  return ui::Text(j.detail)
                      .fontSize(T::Type::Caption)
                      .color(j.failed ? ColorRole::Danger : ColorRole::TextMuted)
                      .elide(TextElide::Right);
                }),
                ui::When(j.active, [&j]() {
                  return ui::ProgressBar(std::clamp(j.fraction, 0.05, 1.0))
                      .barHeight(T::Space::Xs)
                      .color(ColorRole::Accent);
                }));
        rawList->addChild(card, 0.0);
      }
    }
    rawList->relayout(true);
    m_win->relayoutIfDirty(false);
  };

  m_refreshOpsSheet = rebuild;
  rebuild();

  showBottomSheet(m_win, {
      .title = QStringLiteral("File Operations"),
      .content = body,
      .maxWidth = 480.0,
      .maxHeight = 460.0,
      .onDismiss = [this]() { m_refreshOpsSheet = {}; },
  });
}

void FilesApp::openArchiveBrowser(const QString& archivePath) {
  if (archivePath.isEmpty()) return;
  ArchiveBrowserCallbacks cb;
  cb.onExtract = [this](QString archPath, QString destParent, std::vector<std::string> selected) {
    if (m_engine) m_engine->extractArchive(archPath, destParent, std::move(selected));
  };
  cb.onOpenMember = [this](QString localPath) {
    std::string err;
    if (!lerp::files::gio::launchPath(QFile::encodeName(localPath).toStdString(), &err) && !err.empty()) {
      m_win->showToast(QString::fromStdString(err), ToastTone::Danger, 3000);
    }
  };
  cb.onToast = [this](QString msg, ToastTone tone) {
    m_win->showToast(msg, tone, 2800);
  };
  showArchiveBrowserSheet(m_win, archivePath, std::move(cb));
}

void FilesApp::openPermissionsSheetForSelected() {
  const auto sel = selectedPaths();
  std::vector<luciole::DirectoryEntry> entries;
  if (!sel.empty()) {
    for (const QString& p : sel) {
      if (!isRemoteLocation(p) && !isVirtualDir(p)) entries.push_back(FileEngine::makeNativeEntry(p));
    }
  } else if (!m_currentDir.isEmpty() && !isRemoteDir() && !isVirtualDir(m_currentDir)) {
    entries.push_back(FileEngine::makeNativeEntry(m_currentDir));
  }
  if (entries.empty()) {
    m_win->showToast(QStringLiteral("Permissions editing requires local items"), ToastTone::Warning, 2400);
    return;
  }
  showPermissionsAndAclSheet(m_win, std::move(entries), [this]() { reloadDir(); });
}

void FilesApp::openDiskUsageForDir(const QString& dirPath) {
  if (dirPath.isEmpty() || isVirtualDir(dirPath) || isRemoteLocation(dirPath)) {
    m_win->showToast(QStringLiteral("Disk Usage requires a local folder"), ToastTone::Warning, 2400);
    return;
  }
  DiskUsageCallbacks cb;
  cb.onOpenFolder = [this](QString folderPath) {
    m_win->hideOverlay();
    navigateTo(folderPath, true);
  };
  cb.onTrashItem = [this](QString path) {
    if (m_engine) m_engine->trashPaths({path});
  };
  cb.onToast = [this](QString msg, ToastTone tone) {
    m_win->showToast(msg, tone, 2800);
  };
  showDiskUsageSheet(m_win, dirPath, std::move(cb));
}

void FilesApp::promptCompressSelected() {
  if (isVirtualDir(m_currentDir) || isTrashDir() || m_currentDir.isEmpty() || !m_engine) return;
  const std::vector<QString> sel = selectedPaths();
  if (sel.empty()) return;
  const QString defaultExt = QStringLiteral(".zip");
  const QString defaultBase = (sel.size() == 1)
      ? QFileInfo(sel[0]).completeBaseName()
      : QStringLiteral("Archive");
  const QString initial = (defaultBase.isEmpty() ? QStringLiteral("Archive") : defaultBase) + defaultExt;
  InputDialogSpec spec;
  spec.title = QStringLiteral("Compress");
  spec.initialValue = initial;
  spec.confirmLabel = QStringLiteral("Create");
  spec.selectRangeEnd = filenameExtensionOffset(initial);
  spec.validate = [this](const QString& raw) -> QString {
    const QString t = raw.trimmed();
    if (!isValidSingleName(t)) return QStringLiteral("Enter a valid archive name.");
    if (!FileEngine::archiveFormatForName(t).has_value()) {
      return QStringLiteral("Use .zip, .tar.gz, .tar.xz, .tar.zst, .tar.bz2, .tar, or .7z.");
    }
    if (pathExistsOrSymlink(QDir(m_currentDir).filePath(t))) {
      return QStringLiteral("An item with this name already exists.");
    }
    return {};
  };
  spec.onAccept = [this, sel](const QString& rawName) {
    const QString archiveName = rawName.trimmed();
    const auto fmt = FileEngine::archiveFormatForName(archiveName);
    if (!fmt || !m_engine) return;
    const QString outPath = QDir(m_currentDir).filePath(archiveName);
    m_engine->compressItems(sel, outPath, *fmt);
  };
  showInputDialog(m_win, spec);
}

void FilesApp::showAllAppsChooser(const std::vector<std::string>& stdPaths, const std::string& mime) {
  const auto allApps = lerp::files::gio::listAllInstalledApps();
  SearchField* filterField = nullptr;
  auto setAsDefault = std::make_shared<bool>(false);

  auto filteredApps = std::make_shared<std::vector<lerp::files::gio::AppChoice>>(allApps);
  auto* list = new VirtualList();
  list->setRowHeight(T::ControlSize::RowCompact);
  list->setSpacing(T::Space::Xxs);
  list->setImplicitHeight(280.0);
  list->setHeight(280.0);

  struct AppRow final : VirtualRow {
    FlexItem* root = nullptr;
    Label* lbl = nullptr;
    std::shared_ptr<std::vector<lerp::files::gio::AppChoice>> apps;
    std::function<void(int)> onPick;
    QQuickItem* rootItem() const noexcept override { return root; }
    void bind(int index) override {
      boundIndex = index;
      if (index < 0 || index >= static_cast<int>(apps->size())) return;
      lbl->setText(QString::fromStdString((*apps)[static_cast<std::size_t>(index)].name));
    }
  };

  auto onPick = [this, filteredApps, stdPaths, mime, setAsDefault](int idx) {
    if (idx < 0 || idx >= static_cast<int>(filteredApps->size())) return;
    const auto chosen = (*filteredApps)[static_cast<std::size_t>(idx)];
    m_win->hideOverlay();
    if (*setAsDefault && !mime.empty()) {
      lerp::files::gio::setDefaultAppForMime(chosen.id, mime, nullptr);
    }
    std::string err;
    if (!lerp::files::gio::launchPathsWithAppId(chosen.id, stdPaths, &err)) {
      m_win->showToast(err.empty() ? QStringLiteral("Could not launch %1").arg(QString::fromStdString(chosen.name))
                                   : QString::fromStdString(err),
                       ToastTone::Danger, 3200);
    }
  };

  list->setRowFactory([filteredApps, onPick](QQuickItem* parent) -> std::unique_ptr<VirtualRow> {
    auto r = std::make_unique<AppRow>();
    r->apps = filteredApps;
    r->onPick = onPick;
    AppRow* raw = r.get();
    ui::HStack(parent)
        .ref(r->root)
        .padding(T::Space::None, T::Space::Sm + T::Space::Xxs)
        .align(FlexAlign::Center)
        .radius(T::Radius::Md)
        .hover(ColorRole::Surface)
        .onClick([raw]() { if (raw->boundIndex >= 0) raw->onPick(raw->boundIndex); })
        .children(
            ui::Text()
                .ref(r->lbl)
                .fontSize(T::Type::BodySm)
                .color(ColorRole::Text)
                .elide(TextElide::Right)
                .grow(1.0));
    return r;
  });
  list->setCount(static_cast<int>(filteredApps->size()));

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Sm)
      .children(
          ui::SearchField(QStringLiteral("Search installed applications…"))
              .ref(filterField)
              .onTextChanged([allApps, filteredApps, list](const QString& q) {
                const QString trimmed = q.trimmed();
                filteredApps->clear();
                for (const auto& a : allApps) {
                  if (trimmed.isEmpty() || QString::fromStdString(a.name).contains(trimmed, Qt::CaseInsensitive)) {
                    filteredApps->push_back(a);
                  }
                }
                list->setCount(static_cast<int>(filteredApps->size()));
              }),
          ui::When(!mime.empty(), [setAsDefault]() {
            return ui::PreferencesGroup()
                .rows(
                    ui::CheckRow(QStringLiteral("Always use for this file type"))
                        .checked(false)
                        .onToggled([setAsDefault](bool on) { *setAsDefault = on; }));
          }),
          list);

  showBottomSheet(m_win, {
      .title = QStringLiteral("Open With Application"),
      .content = body,
      .maxWidth = 420.0,
      .maxHeight = 460.0,
      .onDismiss = {},
  });
  if (filterField) filterField->focusInput();
}

void FilesApp::promptNewDocument() {
  if (isVirtualDir(m_currentDir) || isTrashDir() || m_currentDir.isEmpty() || !m_engine) return;
  InputDialogSpec spec;
  spec.title = QStringLiteral("New Document");
  spec.initialValue = QStringLiteral("Untitled Document.txt");
  spec.confirmLabel = QStringLiteral("Create");
  spec.selectRangeEnd = filenameExtensionOffset(spec.initialValue);
  spec.validate = [this](const QString& name) -> QString {
    const QString trimmed = name.trimmed();
    if (!isValidSingleName(trimmed)) return QStringLiteral("Enter a valid file name.");
    if (pathExistsOrSymlink(QDir(m_currentDir).filePath(trimmed))) return QStringLiteral("An item with this name already exists.");
    return {};
  };
  spec.onAccept = [this](const QString& rawName) {
    if (m_engine) m_engine->createEmptyFile(m_currentDir, rawName.trimmed());
  };
  showInputDialog(m_win, spec);
}

void FilesApp::promptNewFolder() {
  if (isVirtualDir(m_currentDir) || isTrashDir() || m_currentDir.isEmpty() || !m_engine) return;
  InputDialogSpec spec;
  spec.title = QStringLiteral("New Folder");
  spec.initialValue = QStringLiteral("New Folder");
  spec.confirmLabel = QStringLiteral("Create");
  spec.selectAllOnOpen = true;
  spec.validate = [this](const QString& name) -> QString {
    const QString trimmed = name.trimmed();
    if (!isValidSingleName(trimmed)) return QStringLiteral("Enter a valid folder name.");
    if (pathExistsOrSymlink(QDir(m_currentDir).filePath(trimmed))) return QStringLiteral("An item with this name already exists.");
    return {};
  };
  spec.onAccept = [this](const QString& rawName) {
    if (m_engine) m_engine->createFolder(m_currentDir, rawName.trimmed());
  };
  showInputDialog(m_win, spec);
}

void FilesApp::promptBatchRename(const std::vector<QString>& paths) {
  if (paths.empty() || !m_engine) return;

  std::vector<luciole::DirectoryEntry> entries;
  entries.reserve(paths.size());
  for (const QString& p : paths) entries.push_back(FileEngine::makeNativeEntry(p));

  auto svc = std::make_shared<luciole::BatchRenameService>();
  auto modeState = std::make_shared<luciole::BatchRenameMode>(luciole::BatchRenameMode::Replace);

  ToggleGroup* modeRow = nullptr;
  TextField* findField = nullptr;
  TextField* repField = nullptr;
  Label* prevLbl = nullptr;
  Button* cancelBtn = nullptr;
  Button* applyBtn = nullptr;

  FlexItem* body = ui::VStack()
      .spacing(T::Space::Md)
      .children(
          ui::ToggleGroup()
              .ref(modeRow)
              .options({
                  {QStringLiteral("replace"), QStringLiteral("Replace"), IconId::None},
                  {QStringLiteral("numbering"), QStringLiteral("Numbering"), IconId::None},
                  {QStringLiteral("regex"), QStringLiteral("Regex"), IconId::None},
              })
              .selectedIndex(0, true),
          ui::FormLayout()
              .labelWidth(88.0)
              .row(QStringLiteral("Find / Pattern"),
                   ui::Input(QStringLiteral("Text or regex to match…"))
                       .ref(findField)
                       .controlHeight(T::ControlSize::Md),
                   1.0)
              .row(QStringLiteral("Replace"),
                   ui::Input(QStringLiteral("Replacement text…"))
                       .ref(repField)
                       .controlHeight(T::ControlSize::Md),
                   1.0),
          ui::Text(QStringLiteral("Preparing preview…"))
              .ref(prevLbl)
              .fontSize(T::Type::Caption)
              .color(ColorRole::TextMuted)
              .wrap(true)
              .maxLines(5),
          ui::HStack()
              .spacing(T::Space::Sm)
              .justify(FlexJustify::End)
              .children(
                  ui::Btn(QStringLiteral("Cancel"))
                      .ref(cancelBtn)
                      .variant(ButtonVariant::Ghost)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md),
                  ui::Btn(QStringLiteral("Rename All"))
                      .ref(applyBtn)
                      .variant(ButtonVariant::Primary)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .enabled(false)));

  QPointer<Label> safePrev(prevLbl);
  QPointer<Button> safeApply(applyBtn);
  QPointer<TextField> safeFind(findField);
  QPointer<TextField> safeRep(repField);
  auto applying = std::make_shared<bool>(false);

  auto requestPreview = [svc, modeState, safeFind, safeRep]() {
    auto* rawFind = safeFind.data();
    auto* rawRep = safeRep.data();
    if (!rawFind || !rawRep) return;
    luciole::BatchRenameOptions opts;
    opts.mode = *modeState;
    opts.keepExtensions = true;
    if (*modeState == luciole::BatchRenameMode::Numbering) {
      const QString pat = rawFind->text().trimmed();
      opts.pattern = pat.isEmpty() ? std::string("{name}_{number}") : pat.toStdString();
      opts.start = 1;
      opts.digits = 2;
    } else {
      opts.find = rawFind->text().toStdString();
      opts.replacement = rawRep->text().toStdString();
    }
    svc->preview(std::move(opts));
  };

  auto disp = m_disp;
  svc->setChangedCallback([disp, svc, safePrev, safeApply, applying, requestPreview]() {
    if (!disp->alive.load(std::memory_order_acquire) || !disp->owner) return;
    FilesApp* self = disp->owner.data();
    const auto& snap = svc->snapshot();

    if (snap.phase == luciole::BatchRenamePhase::Ready && !*applying) {
      if (snap.rows && !snap.rows->empty()) {
        QStringList lines;
        const int lim = std::min<int>(4, static_cast<int>(snap.rows->size()));
        for (int i = 0; i < lim; ++i) {
          const auto& r = (*snap.rows)[static_cast<std::size_t>(i)];
          QString line = QString::fromStdString(r.before) + QStringLiteral("  →  ") + QString::fromStdString(r.after);
          if (!r.error.empty()) line += QStringLiteral("  [") + QString::fromStdString(r.error) + QLatin1Char(']');
          lines.append(line);
        }
        if (snap.rows->size() > 4) lines.append(QStringLiteral("… +%1 more").arg(snap.rows->size() - 4));
        if (auto* rawPrev = safePrev.data()) rawPrev->setText(lines.join(QLatin1Char('\n')));
      } else {
        requestPreview();
      }
      if (auto* rawApply = safeApply.data()) rawApply->setEnabled(snap.canApply);
      return;
    }

    if (*applying && !svc->busy()) {
      int renamed = 0;
      int failed = 0;
      if (snap.results) {
        for (const auto& r : *snap.results) {
          if (r.outcome == luciole::BatchRenameOutcome::Renamed) ++renamed;
          else if (r.outcome == luciole::BatchRenameOutcome::Failed ||
                   r.outcome == luciole::BatchRenameOutcome::NeedsAttention ||
                   r.outcome == luciole::BatchRenameOutcome::Unconfirmed) {
            ++failed;
          }
        }
      }
      if (auto receipt = svc->takeReceipt(); receipt && self->m_engine) {
        self->m_engine->recordBatchRenameReceipt(std::move(receipt));
      }
      svc->setChangedCallback({});
      self->invalidateFolderSizeCacheFor(self->m_currentDir);
      self->reloadDir();
      if (failed > 0 && renamed == 0) {
        const QString err = snap.error ? QString::fromStdString(snap.error->message)
                                       : QStringLiteral("Batch rename failed");
        self->m_win->showToast(err, ToastTone::Danger, 3600);
      } else if (failed > 0) {
        self->m_win->showToast(QStringLiteral("Renamed %1 item(s), %2 failed").arg(renamed).arg(failed),
                               ToastTone::Warning, 3400);
      } else if (renamed > 0) {
        self->m_win->showToast(QStringLiteral("Renamed %1 item(s)").arg(renamed), ToastTone::Success, 2400);
      }
    }
  });

  modeRow->setOnChanged([modeState, safeFind, safeRep, requestPreview](const std::vector<int>& idxs) {
    const int idx = idxs.empty() ? 0 : idxs.front();
    auto* rawFind = safeFind.data();
    auto* rawRep = safeRep.data();
    if (idx == 1) {
      *modeState = luciole::BatchRenameMode::Numbering;
      if (rawFind) {
        rawFind->setPlaceholder(QStringLiteral("{name}_{number}"));
        if (rawFind->text().isEmpty()) rawFind->setText(QStringLiteral("{name}_{number}"));
      }
      if (rawRep) rawRep->setEnabled(false);
    } else if (idx == 2) {
      *modeState = luciole::BatchRenameMode::Regex;
      if (rawFind) rawFind->setPlaceholder(QStringLiteral("Regular expression…"));
      if (rawRep) rawRep->setEnabled(true);
    } else {
      *modeState = luciole::BatchRenameMode::Replace;
      if (rawFind) rawFind->setPlaceholder(QStringLiteral("Text to find…"));
      if (rawRep) rawRep->setEnabled(true);
    }
    requestPreview();
  });
  findField->setOnTextChanged([requestPreview](const QString&) { requestPreview(); });
  repField->setOnTextChanged([requestPreview](const QString&) { requestPreview(); });

  cancelBtn->setOnClick([this, svc, applying]() {
    if (!*applying) {
      svc->setChangedCallback({});
      svc->cancel();
    }
    m_win->hideOverlay();
  });
  applyBtn->setOnClick([this, svc, applying]() {
    *applying = true;
    m_win->hideOverlay();
    if (!svc->apply()) {
      svc->setChangedCallback({});
      m_win->showToast(QStringLiteral("Could not apply batch rename"), ToastTone::Danger, 2800);
    }
  });

  svc->prepare(std::move(entries));

  showBottomSheet(m_win, {
      .title = QStringLiteral("Batch Rename %1 Items").arg(paths.size()),
      .content = body,
      .maxWidth = 480.0,
      .maxHeight = 440.0,
      .onDismiss = [svc, applying]() {
        if (!*applying) {
          svc->setChangedCallback({});
          svc->cancel();
        }
      },
  });
  findField->focusInput();
}

void FilesApp::promptRenameSelected() {
  const auto sel = selectedPaths();
  if (sel.size() > 1) {
    promptBatchRename(sel);
    return;
  }
  const auto* e = findSelectedEntry();
  if (!e || !m_engine) return;
  const QString oldPath = e->path;
  const QString oldName = e->name;
  const bool isDir = e->isDir;
  InputDialogSpec spec;
  spec.title = QStringLiteral("Rename");
  spec.initialValue = oldName;
  spec.confirmLabel = QStringLiteral("Rename");
  spec.selectRangeEnd = isDir ? static_cast<int>(oldName.size()) : filenameExtensionOffset(oldName);
  spec.toggleStemOnF2 = !isDir;
  spec.validate = [oldPath, oldName](const QString& rawName) -> QString {
    const QString trimmed = rawName.trimmed();
    if (!isValidSingleName(trimmed)) return QStringLiteral("Enter a valid file name.");
    if (trimmed != oldName) {
      const QString cand = QFileInfo(oldPath).absolutePath() + QLatin1Char('/') + trimmed;
      if (pathExistsOrSymlink(cand)) {
        // Allow case-only renames on case-insensitive filesystems (FAT32/exFAT/NTFS): same (dev, ino)!
        struct stat stOld{}, stCand{};
        const QByteArray oldEnc = QFile::encodeName(oldPath);
        const QByteArray candEnc = QFile::encodeName(cand);
        const bool sameInode = (::lstat(oldEnc.constData(), &stOld) == 0 &&
                                ::lstat(candEnc.constData(), &stCand) == 0 &&
                                stOld.st_dev == stCand.st_dev && stOld.st_ino == stCand.st_ino);
        if (!sameInode) return QStringLiteral("An item with this name already exists.");
      }
    }
    return {};
  };
  spec.onAccept = [this, oldPath](const QString& rawName) {
    const QString newName = rawName.trimmed();
    const QString nextPath = QFileInfo(oldPath).absolutePath() + QLatin1Char('/') + newName;
    if (nextPath == oldPath || !m_engine) return;
    ThumbnailPool::instance().invalidate(oldPath);
    ThumbnailPool::instance().invalidate(nextPath);
    invalidateFolderSizeCacheFor(oldPath);
    m_engine->renameSingle(oldPath, newName);
  };
  showInputDialog(m_win, spec);
}

void FilesApp::showShortcuts() {
  m_win->showShortcutsSheet(QStringLiteral("Files"), {
      {QStringLiteral("Navigation & Search"), {
          {QStringLiteral("Type anywhere"), QStringLiteral("Filter current folder")},
          {QStringLiteral("Ctrl+F / Ctrl+K"), QStringLiteral("Focus search bar")},
          {QStringLiteral("Ctrl+L / / / ~"), QStringLiteral("Inline path bar (Tab completes)")},
          {QStringLiteral("Alt+Left / Right / Up"), QStringLiteral("Back / Forward / Parent folder")},
          {QStringLiteral("Alt+Home"), QStringLiteral("Go to Home folder")},
          {QStringLiteral("Ctrl+D"), QStringLiteral("Add or remove current folder bookmark")},
          {QStringLiteral("Arrows / Home / End"), QStringLiteral("Move selection cursor")},
      }},
      {QStringLiteral("Files & Editing"), {
          {QStringLiteral("Enter / Ctrl+Enter"), QStringLiteral("Open / Open folder in new tab")},
          {QStringLiteral("F2"), QStringLiteral("Rename (or Batch Rename when multi-selected)")},
          {QStringLiteral("Ctrl+Shift+N"), QStringLiteral("New Folder")},
          {QStringLiteral("Ctrl+C / X / V"), QStringLiteral("Copy / Cut / Paste (with conflict dialog)")},
          {QStringLiteral("Ctrl+Shift+C / Ctrl+M"), QStringLiteral("Copy Path / Create Symbolic Link")},
          {QStringLiteral("Del / Shift+Del"), QStringLiteral("Move to Trash / Delete permanently")},
          {QStringLiteral("Ctrl+Z / Ctrl+Shift+Z"), QStringLiteral("Undo / Redo")},
          {QStringLiteral("Alt+Enter / Ctrl+I"), QStringLiteral("File properties & permissions")},
          {QStringLiteral("F4 / Ctrl+."), QStringLiteral("Open terminal in current folder")},
      }},
      {QStringLiteral("View & Tabs"), {
          {QStringLiteral("Space / F8"), QStringLiteral("Toggle preview pane")},
          {QStringLiteral("Ctrl+1 / 2 / 3"), QStringLiteral("List / Grid / Columns view")},
          {QStringLiteral("Ctrl+T / W / Shift+T"), QStringLiteral("New / Close / Reopen tab")},
          {QStringLiteral("Ctrl+Tab / Alt+1..9"), QStringLiteral("Switch tabs (Middle-click closes)")},
          {QStringLiteral("F3 / Shift+F5 / Shift+F6"), QStringLiteral("Split view / Copy / Move to other pane")},
          {QStringLiteral("F9 / F10 / Ctrl+H"), QStringLiteral("Sidebar / Folder menu / Hidden files")},
      }},
  });
}

} // namespace lerp::files
