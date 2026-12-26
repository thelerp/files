#include "FileEngine.hpp"

#include "fs/filename.h"
#include "operations/copy_receipt.h"
#include "operations/create_receipt.h"
#include "operations/move_receipt.h"
#include "operations/rename_receipt.h"
#include "operations/transfer_pacing.h"
#include "operations/trash_receipt.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>

// Isolate GLib/GIO headers from Qt's signals/slots/emit keyword macros.
#undef signals
#undef slots
#undef emit
#include "fs/location_mount.h"
#include "fs/mount_interaction.h"

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <unordered_map>
#include <utility>

namespace lerp::files {

struct FileEngine::MountImpl {
  std::unique_ptr<luciole::LocationMount> active;
};

struct FileEngine::JobRecord {
  using Service = std::variant<
      std::monostate,
      std::shared_ptr<luciole::TransferService>,
      std::shared_ptr<luciole::ArchiveService>,
      std::shared_ptr<luciole::TrashService>,
      std::shared_ptr<luciole::RestoreService>,
      std::shared_ptr<luciole::EmptyTrashService>,
      std::shared_ptr<luciole::RenameService>,
      std::shared_ptr<luciole::BatchRenameService>,
      std::shared_ptr<luciole::CreateService>>;

  std::uint64_t id = 0;
  QString title;
  QString detail;
  QString report;
  double fraction = 0.08;
  bool active = true;
  bool pausable = false;
  bool paused = false;
  bool cancellable = true;
  bool retryable = false;
  bool failed = false;
  bool succeeded = false;
  Service service;
};

namespace {

QString formatRate(std::uint64_t bps) {
  return formatBytes(static_cast<qint64>(bps)) + QStringLiteral("/s");
}

QString formatEta(std::uint64_t remainingBytes, std::uint64_t bps) {
  if (bps == 0) return {};
  const std::uint64_t secs = remainingBytes / bps;
  if (secs < 2) return {};
  if (secs < 60) return QStringLiteral("%1s").arg(secs);
  if (secs < 3600) return QStringLiteral("%1m %2s").arg(secs / 60).arg(secs % 60);
  return QStringLiteral("%1h %2m").arg(secs / 3600).arg((secs % 3600) / 60);
}

QString firstTransferError(const std::vector<luciole::TransferResult>& results) {
  for (const auto& r : results) {
    if (r.error && !r.error->message.empty()) return QString::fromStdString(r.error->message);
    if (!r.children.empty()) {
      const QString childErr = firstTransferError(r.children);
      if (!childErr.isEmpty()) return childErr;
    }
  }
  return {};
}

QString lastSucceededDest(const std::vector<luciole::TransferResult>& results) {
  for (auto it = results.rbegin(); it != results.rend(); ++it) {
    if ((it->outcome == luciole::TransferOutcome::Moved ||
         it->outcome == luciole::TransferOutcome::Copied ||
         it->outcome == luciole::TransferOutcome::Linked) &&
        it->destination) {
      return FileEngine::localPathFromLocation(*it->destination);
    }
  }
  return {};
}

} // namespace

void FileEngine::updateTransferJobFields(JobRecord& job, const luciole::TransferService& svc, bool isMove) {
  const auto p = svc.progress();
  const auto flush = svc.flushPhase();
  const QString verb = isMove ? QStringLiteral("Moving") : QStringLiteral("Copying");
  job.pausable = svc.canPause();
  job.paused = svc.paused();
  job.cancellable = svc.busy();

  if (flush == luciole::TransferFlush::Device || flush == luciole::TransferFlush::Final) {
    job.detail = QStringLiteral("Syncing to device…");
    job.fraction = 0.98;
  } else if (svc.paused()) {
    job.detail = QStringLiteral("%1 paused").arg(verb);
    if (p.bytesTotal && *p.bytesTotal > 0) {
      job.fraction = std::clamp(static_cast<double>(p.bytes) / static_cast<double>(*p.bytesTotal), 0.05, 0.99);
    }
  } else if (p.bytesTotal && *p.bytesTotal > 0) {
    job.fraction = std::clamp(static_cast<double>(p.bytes) / static_cast<double>(*p.bytesTotal), 0.05, 0.99);
    QString lbl = QStringLiteral("%1 / %2")
                      .arg(formatBytes(static_cast<qint64>(p.bytes)),
                           formatBytes(static_cast<qint64>(*p.bytesTotal)));
    if (p.bytesPerSecond && *p.bytesPerSecond > 0) {
      lbl += QStringLiteral(" · ") + formatRate(*p.bytesPerSecond);
    }
    if (p.etaBytesPerSecond && *p.etaBytesPerSecond > 0 && *p.bytesTotal > p.bytes) {
      const QString eta = formatEta(*p.bytesTotal - p.bytes, *p.etaBytesPerSecond);
      if (!eta.isEmpty()) lbl += QStringLiteral(" · ") + eta;
    }
    job.detail = lbl;
  } else if (p.total > 0) {
    job.fraction = std::clamp(static_cast<double>(p.completed) / static_cast<double>(p.total), 0.05, 0.99);
    job.detail = QStringLiteral("%1 of %2").arg(p.completed).arg(p.total);
  } else {
    job.detail = verb + QStringLiteral("…");
    job.fraction = 0.08;
  }
}

FileEngine::FileEngine(FileEngineCallbacks callbacks)
    : m_cb(std::move(callbacks))
    , m_templates(std::make_unique<luciole::TemplateCatalog>())
    , m_driveMonitor(std::make_unique<luciole::DriveMonitor>())
    , m_mount(std::make_unique<MountImpl>()) {
  m_driveMonitor->setChangedCallback([this, alive = m_alive]() {
    if (*alive && m_cb.onDrivesChanged) m_cb.onDrivesChanged();
  });
  m_driveMonitor->setUsageChangedCallback([this, alive = m_alive]() {
    if (*alive && m_cb.onDrivesChanged) m_cb.onDrivesChanged();
  });
}

FileEngine::~FileEngine() {
  shutdown();
}

bool FileEngine::isUriLocation(const QString& pathOrUri) {
  const int sep = pathOrUri.indexOf(QLatin1String("://"));
  if (sep <= 0) return false;
  for (int i = 0; i < sep; ++i) {
    const QChar c = pathOrUri[i];
    if (!c.isLetterOrNumber() && c != QLatin1Char('+') && c != QLatin1Char('-') && c != QLatin1Char('.')) {
      return false;
    }
  }
  return true;
}

luciole::Location FileEngine::locationFromLocalPath(const QString& path) {
  const QByteArray encoded = QFile::encodeName(QDir::cleanPath(path));
  return luciole::Location::fromPath(std::string(encoded.constData(), static_cast<std::size_t>(encoded.size())));
}

luciole::Location FileEngine::locationFromPathOrUri(const QString& pathOrUri) {
  if (pathOrUri == QLatin1String("trash://") || pathOrUri == QLatin1String("trash:///")) {
    return luciole::Location::trash();
  }
  if (pathOrUri == QLatin1String("recent://") || pathOrUri == QLatin1String("recent:///")) {
    return luciole::Location::recent();
  }
  if (pathOrUri == QLatin1String("network://") || pathOrUri == QLatin1String("network:///")) {
    return luciole::Location::network();
  }
  if (isUriLocation(pathOrUri)) {
    return luciole::Location::fromUri(pathOrUri.toStdString());
  }
  return locationFromLocalPath(pathOrUri);
}

QString FileEngine::localPathFromLocation(const luciole::Location& loc) {
  if (auto p = loc.nativePath()) {
    return QFile::decodeName(QByteArray(p->data(), static_cast<qsizetype>(p->size())));
  }
  return QString::fromStdString(loc.uri());
}

QString FileEngine::displayPathFromLocation(const luciole::Location& loc) {
  if (auto p = loc.nativePath()) {
    return QFile::decodeName(QByteArray(p->data(), static_cast<qsizetype>(p->size())));
  }
  return QString::fromStdString(loc.uri());
}

luciole::DirectoryEntry FileEngine::makeNativeEntry(const QString& path) {
  const QByteArray encoded = QFile::encodeName(QDir::cleanPath(path));
  const std::string rawPath(encoded.constData(), static_cast<std::size_t>(encoded.size()));
  const std::filesystem::path fsp(rawPath);
  const std::string name = fsp.filename().native();

  luciole::DirectoryEntry entry;
  entry.id = 1;
  entry.place = luciole::Location::fromPath(rawPath);
  entry.name = name;
  entry.setDisplayName(luciole::filenameDisplayText(name));

  struct stat st{};
  if (::lstat(rawPath.c_str(), &st) == 0) {
    entry.symlink = S_ISLNK(st.st_mode);
    if (S_ISDIR(st.st_mode)) entry.type = luciole::FileType::Directory;
    else if (S_ISREG(st.st_mode)) entry.type = luciole::FileType::Regular;
    else if (S_ISLNK(st.st_mode)) entry.type = luciole::FileType::Symlink;
    else entry.type = luciole::FileType::Special;
    entry.size = static_cast<std::uint64_t>(std::max<off_t>(0, st.st_size));
    entry.modifiedSeconds = static_cast<std::uint64_t>(std::max<time_t>(0, st.st_mtim.tv_sec));
    entry.setIdentity(luciole::localFileIdentity(static_cast<std::uint64_t>(st.st_dev),
                                                 static_cast<std::uint64_t>(st.st_ino)));
    if (entry.symlink) {
      struct stat targetSt{};
      if (::stat(rawPath.c_str(), &targetSt) == 0 && S_ISDIR(targetSt.st_mode)) {
        entry.linksToDirectory = true;
      }
    }
  }
  return entry;
}

luciole::DirectoryEntry FileEngine::makeEntryForPathOrUri(const QString& pathOrUri, const QString& displayName,
                                                          const QString& origPath, bool isDir, bool isSymlink) {
  if (!isUriLocation(pathOrUri)) {
    return makeNativeEntry(pathOrUri);
  }
  if (pathOrUri.startsWith(QLatin1String("trash://"))) {
    return makeTrashEntry(pathOrUri, displayName.isEmpty() ? QFileInfo(pathOrUri).fileName() : displayName,
                          origPath, isDir, isSymlink);
  }
  luciole::DirectoryEntry entry;
  entry.id = 1;
  const luciole::Location loc = locationFromPathOrUri(pathOrUri);
  entry.place = loc;
  entry.name = loc.basename().value_or(displayName.toStdString());
  entry.setDisplayName(displayName.isEmpty() ? loc.displayName().value_or(entry.name) : displayName.toStdString());
  entry.symlink = isSymlink;
  entry.type = isSymlink ? luciole::FileType::Symlink
                         : (isDir ? luciole::FileType::Directory : luciole::FileType::Regular);
  return entry;
}

luciole::DirectoryEntry FileEngine::makeTrashEntry(const QString& trashUri, const QString& displayName,
                                                   const QString& origPath, bool isDir, bool isSymlink) {
  luciole::DirectoryEntry entry;
  entry.id = 1;
  const luciole::Location loc = luciole::Location::fromUri(trashUri.toStdString());
  entry.place = loc;
  entry.name = loc.basename().value_or(displayName.toStdString());
  entry.setDisplayName(displayName.toStdString());
  entry.symlink = isSymlink;
  entry.type = isSymlink ? luciole::FileType::Symlink
                         : (isDir ? luciole::FileType::Directory : luciole::FileType::Regular);
  if (!origPath.isEmpty()) {
    luciole::TrashInfo ti;
    ti.original = locationFromPathOrUri(origPath);
    entry.setTrash(std::move(ti));
  }
  return entry;
}

std::optional<luciole::ArchiveFormat> FileEngine::archiveFormatForName(const QString& fileName) {
  const QString low = fileName.toLower();
  if (low.endsWith(QLatin1String(".tar.gz")) || low.endsWith(QLatin1String(".tgz"))) return luciole::ArchiveFormat::TarGzip;
  if (low.endsWith(QLatin1String(".tar.xz")) || low.endsWith(QLatin1String(".txz"))) return luciole::ArchiveFormat::TarXz;
  if (low.endsWith(QLatin1String(".tar.bz2")) || low.endsWith(QLatin1String(".tbz2"))) return luciole::ArchiveFormat::TarBzip2;
  if (low.endsWith(QLatin1String(".tar.zst")) || low.endsWith(QLatin1String(".tzst"))) return luciole::ArchiveFormat::TarZstd;
  if (low.endsWith(QLatin1String(".tar"))) return luciole::ArchiveFormat::Tar;
  if (low.endsWith(QLatin1String(".7z"))) return luciole::ArchiveFormat::SevenZip;
  if (low.endsWith(QLatin1String(".zip")) || low.endsWith(QLatin1String(".cbz"))) return luciole::ArchiveFormat::Zip;
  return std::nullopt;
}

namespace {

QString extractLowerSuffix(const QString& name) {
  const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
  if (dot <= 0 || dot + 1 >= name.size()) return {};
  return name.mid(dot + 1).toLower();
}

QString formatModifiedFast(std::uint64_t seconds) {
  if (seconds == 0) return QStringLiteral("—");
  const auto t = static_cast<std::time_t>(seconds);
  struct tm localTm {};
  if (::localtime_r(&t, &localTm) == nullptr) {
    return formatModified(QDateTime::fromSecsSinceEpoch(static_cast<qint64>(seconds)));
  }
  char buf[32];
  const int len = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                                localTm.tm_year + 1900, localTm.tm_mon + 1, localTm.tm_mday,
                                localTm.tm_hour, localTm.tm_min);
  if (len <= 0) return QStringLiteral("—");
  return QString::fromLatin1(buf, len);
}

QString mimeForExtensionCached(const QString& name, const QString& lowSuffix) {
  if (lowSuffix.isEmpty()) return QStringLiteral("application/octet-stream");
  thread_local QMimeDatabase mimeDb;
  thread_local std::unordered_map<std::string, QString> cache;
  const std::string key = lowSuffix.toStdString();
  if (const auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  const QString mime = mimeDb.mimeTypeForFile(name, QMimeDatabase::MatchExtension).name();
  if (cache.size() >= 1024) cache.clear();
  cache.emplace(key, mime);
  return mime;
}

struct SharedNativeFolder {
  const luciole::Location* ptr = nullptr;
  QString folderPath;
  QString folderPrefix;
  bool fastNative = false;
};

SharedNativeFolder resolveSharedFolder(const luciole::Location* folder) {
  SharedNativeFolder out;
  out.ptr = folder;
  if (!folder || folder->isTrash() || folder->isRecent() || folder->isNetworkDiscovery()) {
    return out;
  }
  if (const auto np = folder->nativePath()) {
    out.folderPath = QFile::decodeName(QByteArray(np->data(), static_cast<qsizetype>(np->size())));
    out.folderPrefix = out.folderPath.endsWith(QLatin1Char('/'))
        ? out.folderPath
        : (out.folderPath + QLatin1Char('/'));
    out.fastNative = true;
  }
  return out;
}

FileEntry buildFileEntry(const luciole::DirectoryEntry& src, const SharedNativeFolder* sharedFolder) {
  FileEntry e;
  const std::string& disp = src.displayName();
  e.name = QString::fromUtf8(disp.data(), static_cast<qsizetype>(disp.size()));

  const bool useFastNative = sharedFolder && sharedFolder->fastNative &&
                             src.place.folder() == sharedFolder->ptr &&
                             !src.recentTarget() &&
                             !(src.type == luciole::FileType::Shortcut && src.shortcutTarget() != nullptr);

  bool isNative = false;
  if (useFastNative) {
    isNative = true;
    e.path = sharedFolder->folderPrefix +
             QFile::decodeName(QByteArray(src.name.data(), static_cast<qsizetype>(src.name.size())));
    e.origPath = src.parentDisplayName().empty()
        ? sharedFolder->folderPath
        : QString::fromStdString(src.parentDisplayName());
  } else {
    const luciole::Location opLoc = src.location();
    const luciole::Location navLoc = src.recentTarget() ? *src.recentTarget()
                                                        : (src.isFolderLink() ? src.navigationLocation() : opLoc);
    isNative = navLoc.isNative();
    if (opLoc.isTrash()) {
      e.trashUri = QString::fromStdString(opLoc.uri());
      e.path = FileEngine::localPathFromLocation(opLoc);
      if (const auto* ti = src.trash(); ti && ti->original) {
        e.origPath = FileEngine::displayPathFromLocation(*ti->original);
      }
    } else {
      e.path = FileEngine::localPathFromLocation(navLoc);
      if (!src.parentDisplayName().empty()) {
        e.origPath = QString::fromStdString(src.parentDisplayName());
      } else if (auto par = navLoc.parent()) {
        e.origPath = FileEngine::displayPathFromLocation(*par);
      }
    }
  }

  e.isSymlink = src.symlink;
  e.isDir = (src.type == luciole::FileType::Directory) || src.linksToDirectory || src.isFolderLink() ||
            (src.type == luciole::FileType::Mountable);
  e.isHidden = src.hidden;
  e.isExecutable = !e.isDir && src.access.execute.value_or(false);
  // Never perform synchronous ::stat() on symlinks during directory listing conversion;
  // broken-link state is checked lazily when activating or inspecting an individual entry.

  e.sizeBytes = (!e.isDir && src.size) ? static_cast<qint64>(*src.size) : 0;
  e.modifiedMs = src.modifiedSeconds ? static_cast<qint64>(*src.modifiedSeconds) * 1000LL : 0;
  e.modifiedText = src.modifiedSeconds ? formatModifiedFast(*src.modifiedSeconds) : QStringLiteral("—");

  const QString lowSuffix = e.isDir ? QString() : extractLowerSuffix(e.name);
  if (src.contentType && !src.contentType->empty()) {
    e.mimeType = QString::fromUtf8(src.contentType->data(), static_cast<qsizetype>(src.contentType->size()));
  } else if (e.isDir) {
    e.mimeType = QStringLiteral("inode/directory");
  } else {
    e.mimeType = mimeForExtensionCached(e.name, lowSuffix);
  }

  if (src.icon && !src.icon->names.empty()) {
    const std::string& front = src.icon->names.front();
    e.iconName = QString::fromUtf8(front.data(), static_cast<qsizetype>(front.size()));
  } else {
    e.iconName = iconNameForEntry(e.isDir, lowSuffix, e.mimeType);
  }

  e.typeText = src.type == luciole::FileType::Mountable
      ? QStringLiteral("Network Share")
      : typeTextForEntry(e.isDir, e.isSymlink, lowSuffix, e.mimeType);
  e.sizeText = e.isDir ? QStringLiteral("—") : formatBytes(e.sizeBytes);
  e.hasThumb = !e.isDir && isNative && isThumbnailableSuffix(lowSuffix);
  return e;
}

} // namespace

FileEntry FileEngine::toFileEntry(const luciole::DirectoryEntry& src) {
  return buildFileEntry(src, nullptr);
}

QVector<FileEntry> FileEngine::toFileEntries(const luciole::DirectoryEntries& entries, bool showHidden) {
  QVector<FileEntry> out;
  const std::size_t n = entries.size();
  out.reserve(static_cast<qsizetype>(n));

  SharedNativeFolder cachedFolder;
  if (const auto* cat = entries.catalogue(); cat && cat->folder) {
    cachedFolder = resolveSharedFolder(cat->folder.get());
  }

  for (std::size_t i = 0; i < n; ++i) {
    if (const auto* full = entries.known(i)) {
      if (!showHidden && full->hidden) continue;
      if (const auto* folder = full->place.folder(); folder && folder != cachedFolder.ptr) {
        cachedFolder = resolveSharedFolder(folder);
      }
      out.append(buildFileEntry(*full, &cachedFolder));
    } else {
      const auto brief = entries.brief(i);
      if (!showHidden && brief.hidden) continue;
      FileEntry e;
      e.name = QString::fromUtf8(brief.displayName.data(), static_cast<qsizetype>(brief.displayName.size()));
      bool isNative = false;
      if (cachedFolder.fastNative) {
        isNative = true;
        e.path = cachedFolder.folderPrefix +
                 QFile::decodeName(QByteArray(brief.name.data(), static_cast<qsizetype>(brief.name.size())));
        e.origPath = cachedFolder.folderPath;
      } else {
        const luciole::Location loc = entries.location(i);
        e.path = localPathFromLocation(loc);
        isNative = loc.isNative();
      }
      e.isDir = (brief.type == luciole::FileType::Directory) || brief.linksToDirectory;
      e.isSymlink = brief.symlink;
      e.isHidden = brief.hidden;
      const QString lowSuffix = e.isDir ? QString() : extractLowerSuffix(e.name);
      e.mimeType = e.isDir ? QStringLiteral("inode/directory") : mimeForExtensionCached(e.name, lowSuffix);
      e.iconName = iconNameForEntry(e.isDir, lowSuffix, e.mimeType);
      e.typeText = typeTextForEntry(e.isDir, e.isSymlink, lowSuffix, e.mimeType);
      e.sizeText = QStringLiteral("—");
      e.modifiedText = QStringLiteral("—");
      e.hasThumb = !e.isDir && isNative && isThumbnailableSuffix(lowSuffix);
      out.append(std::move(e));
    }
  }
  return out;
}

// Drives & Remote Mounts

void FileEngine::startDriveMonitor() {
  if (m_driveMonitor) {
    m_driveMonitor->start();
    m_driveMonitor->refreshUsage();
  }
}

const std::vector<luciole::Drive>& FileEngine::drives() const {
  return m_driveMonitor->drives();
}

const luciole::Drive* FileEngine::findDrive(const std::string& key) const {
  return m_driveMonitor ? m_driveMonitor->find(key) : nullptr;
}

void FileEngine::refreshDriveUsage(luciole::DriveUsageScope scope) {
  if (m_driveMonitor) m_driveMonitor->refreshUsage(scope);
}

void FileEngine::attachMountPromptHandler() {
  if (!m_mount || !m_mount->active) return;
  auto& inter = m_mount->active->interaction();
  m_shownMountPromptId = 0;
  m_mount->active->setChangedCallback([this, alive = m_alive, &inter]() {
    if (!*alive || !m_mount || !m_mount->active) return;
    const auto& pr = inter.prompt();
    if (!pr || pr->id == 0 || pr->id == m_shownMountPromptId) return;
    m_shownMountPromptId = pr->id;

    MountPromptView view;
    view.id = pr->id;
    view.message = QString::fromStdString(pr->message);
    view.user = QString::fromStdString(pr->user);
    view.domain = QString::fromStdString(pr->domain);
    view.isPassword = pr->password;
    view.needUsername = (pr->flags & G_ASK_PASSWORD_NEED_USERNAME) != 0;
    view.needDomain = (pr->flags & G_ASK_PASSWORD_NEED_DOMAIN) != 0;
    view.needPassword = (pr->flags & G_ASK_PASSWORD_NEED_PASSWORD) != 0;
    view.allowAnonymous = (pr->flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED) != 0;
    for (const auto& c : pr->choices) view.choices.append(QString::fromStdString(c));

    if (m_cb.onMountPrompt) {
      const std::uint64_t pid = pr->id;
      m_cb.onMountPrompt(std::move(view), [this, alive, pid](std::optional<MountAnswerInput> ans) {
        if (!*alive || !m_mount || !m_mount->active) return;
        if (m_shownMountPromptId == pid) m_shownMountPromptId = 0;
        auto& intr = m_mount->active->interaction();
        if (!ans) {
          intr.cancel();
          return;
        }
        if (ans->choiceIndex >= 0) {
          intr.choose(pid, static_cast<std::size_t>(ans->choiceIndex));
        } else {
          luciole::MountCredentials cred;
          cred.user = ans->user.toStdString();
          cred.domain = ans->domain.toStdString();
          cred.password = ans->password.toStdString();
          cred.anonymous = ans->anonymous;
          intr.answer(pid, cred);
        }
      });
    } else {
      inter.cancel();
    }
  });
}

void FileEngine::mountDrive(const std::string& key, std::function<void(bool, QString, QString)> done) {
  if (!m_driveMonitor) {
    if (done) done(false, {}, QStringLiteral("Drive monitor unavailable"));
    return;
  }
  if (m_mount->active) m_mount->active->cancel();
  m_mount->active = std::make_unique<luciole::LocationMount>();
  attachMountPromptHandler();
  m_driveMonitor->mount(key, *m_mount->active, [alive = m_alive, done = std::move(done)](
                                                   std::expected<luciole::Location, luciole::FileError> res) {
    if (!*alive || !done) return;
    if (res) {
      done(true, localPathFromLocation(*res), {});
    } else if (res.error().kind == luciole::FileErrorKind::Cancelled) {
      done(false, {}, {});
    } else {
      done(false, {}, QString::fromStdString(res.error().message));
    }
  });
}

void FileEngine::removeDrive(const std::string& key, std::function<void(luciole::DriveRemoveResult)> done) {
  if (!m_driveMonitor) {
    luciole::DriveRemoveResult r;
    r.error = "Drive monitor unavailable";
    if (done) done(std::move(r));
    return;
  }
  m_driveMonitor->remove(key, [alive = m_alive, done = std::move(done)](luciole::DriveRemoveResult res) {
    if (*alive && done) done(std::move(res));
  });
}

void FileEngine::mountLocation(const QString& uriOrPath, std::function<void(bool, QString, QString)> done) {
  if (m_mount->active) m_mount->active->cancel();
  m_mount->active = std::make_unique<luciole::LocationMount>();
  attachMountPromptHandler();
  const luciole::Location loc = locationFromPathOrUri(uriOrPath);
  m_mount->active->start(loc, [alive = m_alive, done = std::move(done)](
                                  std::expected<luciole::Location, luciole::FileError> res) {
    if (!*alive || !done) return;
    if (res) {
      done(true, localPathFromLocation(*res), {});
    } else if (res.error().kind == luciole::FileErrorKind::Cancelled) {
      done(false, {}, {});
    } else {
      done(false, {}, QString::fromStdString(res.error().message));
    }
  });
}

// Multi-Job Coordination & Notifications

std::shared_ptr<FileEngine::JobRecord> FileEngine::addJob(QString title) {
  auto job = std::make_shared<JobRecord>();
  job->id = m_nextJobId++;
  job->title = std::move(title);
  m_jobs.push_back(job);
  trimFinishedJobs();
  syncJobSummary();
  return job;
}

void FileEngine::trimFinishedJobs() {
  constexpr std::size_t kMaxFinished = 20;
  std::size_t finished = 0;
  for (const auto& j : m_jobs) {
    if (!j->active) ++finished;
  }
  while (finished > kMaxFinished) {
    auto it = std::find_if(m_jobs.begin(), m_jobs.end(), [](const auto& j) { return !j->active; });
    if (it == m_jobs.end()) break;
    m_jobs.erase(it);
    --finished;
  }
}

void FileEngine::syncJobSummary() {
  int activeCount = 0;
  std::shared_ptr<JobRecord> primary;
  double sumFrac = 0.0;
  for (const auto& j : m_jobs) {
    if (j->active) {
      ++activeCount;
      sumFrac += j->fraction;
      if (!primary) primary = j;
    }
  }
  if (m_cb.onProgress) {
    if (activeCount == 0 || !primary) {
      m_cb.onProgress(false, false, false, {}, 0.0, 0);
    } else if (activeCount == 1) {
      const QString lbl = primary->detail.isEmpty() ? primary->title
                                                    : QStringLiteral("%1 · %2").arg(primary->title, primary->detail);
      m_cb.onProgress(true, primary->pausable, primary->paused, lbl, primary->fraction, 1);
    } else {
      const QString lbl = QStringLiteral("%1 operations active").arg(activeCount);
      m_cb.onProgress(true, primary->pausable, primary->paused, lbl,
                      std::clamp(sumFrac / static_cast<double>(activeCount), 0.05, 0.99), activeCount);
    }
  }
  if (m_cb.onJobsChanged) m_cb.onJobsChanged();
}

void FileEngine::notifyToast(const QString& msg, EngineToastTone tone, int durationMs,
                             const QString& actionLabel, std::function<void()> actionCb) {
  if (m_cb.onToast) m_cb.onToast(msg, tone, durationMs, actionLabel, std::move(actionCb));
}

void FileEngine::notifyReload(const QString& selectPath) {
  if (m_cb.onReloadNeeded) m_cb.onReloadNeeded(selectPath);
}

void FileEngine::showConflictOnce(std::uint64_t conflictId, const luciole::TransferConflict& conflict,
                                  bool allowReplace,
                                  std::function<void(luciole::TransferConflictChoice, bool)> resolver) {
  if (conflictId == 0 || m_shownConflictId == conflictId) return;
  m_shownConflictId = conflictId;
  if (m_cb.onConflict) {
    m_cb.onConflict(conflict, allowReplace, [this, alive = m_alive, conflictId, resolver = std::move(resolver)](
                                                luciole::TransferConflictChoice ch, bool applyAll) {
      if (!*alive) return;
      if (m_shownConflictId == conflictId) m_shownConflictId = 0;
      resolver(ch, applyAll);
    });
  } else {
    resolver(luciole::TransferConflictChoice::Cancel, false);
  }
}

void FileEngine::showPasswordOnce(std::uint64_t reqId, const luciole::ArchivePasswordRequest& req,
                                  std::function<void(std::optional<QString>)> resolver) {
  if (reqId == 0 || m_shownPasswordId == reqId) return;
  m_shownPasswordId = reqId;
  if (m_cb.onPasswordRequest) {
    m_cb.onPasswordRequest(req, [this, alive = m_alive, reqId, resolver = std::move(resolver)](
                                    std::optional<QString> pwd) {
      if (!*alive) return;
      if (m_shownPasswordId == reqId) m_shownPasswordId = 0;
      resolver(std::move(pwd));
    });
  } else {
    resolver(std::nullopt);
  }
}

void FileEngine::showArchiveLinksOnce(std::uint64_t reqId,
                                      const std::shared_ptr<const luciole::ArchiveLinkRequest>& req,
                                      std::function<void(std::optional<luciole::ArchiveLinkChoice>)> resolver) {
  if (reqId == 0 || !req || m_shownLinkRequestId == reqId) return;
  m_shownLinkRequestId = reqId;
  if (m_cb.onArchiveLinkRequest) {
    m_cb.onArchiveLinkRequest(req, [this, alive = m_alive, reqId, resolver = std::move(resolver)](
                                       std::optional<luciole::ArchiveLinkChoice> choice) {
      if (!*alive) return;
      if (m_shownLinkRequestId == reqId) m_shownLinkRequestId = 0;
      resolver(choice);
    });
  } else {
    resolver(std::nullopt);
  }
}

// File Operations (Multi-Job Concurrent)

void FileEngine::startTransfer(const std::vector<QString>& sources, const QString& destDir, bool isMove) {
  if (sources.empty() || destDir.isEmpty()) return;

  std::vector<luciole::Location> srcLocs;
  srcLocs.reserve(sources.size());
  for (const QString& s : sources) srcLocs.push_back(locationFromPathOrUri(s));

  luciole::TransferRequest req{
      .sources = std::move(srcLocs),
      .destination = locationFromPathOrUri(destDir),
      .action = isMove ? luciole::TransferAction::Move : luciole::TransferAction::Copy,
      .allowMerge = true,
  };

  auto svc = std::make_shared<luciole::TransferService>();
  svc->useOperationHistory();
  const QString title = sources.size() == 1
      ? QStringLiteral("%1 %2").arg(isMove ? QStringLiteral("Moving") : QStringLiteral("Copying"),
                                    QFileInfo(sources[0]).fileName())
      : QStringLiteral("%1 %2 items").arg(isMove ? QStringLiteral("Moving") : QStringLiteral("Copying"))
            .arg(sources.size());
  auto job = addJob(title);
  job->service = svc;

  svc->setChangedCallback([this, alive = m_alive, job, svc, isMove]() {
    if (!*alive) return;
    if (auto conflict = svc->conflict()) {
      showConflictOnce(conflict->id, *conflict, /*allowReplace=*/true,
                       [svc, cid = conflict->id](luciole::TransferConflictChoice ch, bool all) {
                         svc->resolve(cid, ch, all);
                       });
    }
    if (svc->busy()) {
      updateTransferJobFields(*job, *svc, isMove);
      syncJobSummary();
      return;
    }

    const auto& results = svc->results();
    int okCount = 0;
    int failCount = 0;
    int cancelCount = 0;
    for (const auto& r : results) {
      if (r.outcome == luciole::TransferOutcome::Moved ||
          r.outcome == luciole::TransferOutcome::Copied ||
          r.outcome == luciole::TransferOutcome::Linked) {
        ++okCount;
      } else if (r.outcome == luciole::TransferOutcome::Cancelled) {
        ++cancelCount;
      } else if (r.outcome == luciole::TransferOutcome::Failed || r.outcome == luciole::TransferOutcome::Partial) {
        ++failCount;
      }
    }

    if (auto mr = svc->takeReceipt()) pushHistory(std::move(mr));
    else if (auto cr = svc->takeCopyReceipt()) pushHistory(std::move(cr));

    const QString selDest = lastSucceededDest(results);
    const QString errMsg = firstTransferError(results);
    job->active = false;
    job->pausable = false;
    job->paused = false;
    job->cancellable = false;
    job->retryable = (svc->retryable() > 0);
    job->report = QString::fromStdString(svc->report());
    job->fraction = (failCount == 0 && cancelCount == 0) ? 1.0 : job->fraction;
    job->failed = (failCount > 0);
    job->succeeded = (failCount == 0 && cancelCount == 0 && okCount > 0);
    if (failCount > 0 && okCount == 0) job->detail = errMsg.isEmpty() ? QStringLiteral("Failed") : errMsg;
    else if (failCount > 0) job->detail = QStringLiteral("%1 succeeded, %2 failed").arg(okCount).arg(failCount);
    else if (cancelCount > 0 && okCount == 0) job->detail = QStringLiteral("Cancelled");
    else job->detail = isMove ? QStringLiteral("Moved %1 item(s)").arg(okCount)
                              : QStringLiteral("Copied %1 item(s)").arg(okCount);

    // Keep service alive only if retryable; otherwise release to free memory.
    if (!job->retryable) {
      svc->setChangedCallback({});
      job->service = std::monostate{};
    }
    trimFinishedJobs();
    syncJobSummary();
    notifyReload(selDest);

    if (failCount > 0 && okCount == 0) {
      notifyToast(errMsg.isEmpty() ? QStringLiteral("Transfer failed") : errMsg, EngineToastTone::Danger, 4200);
    } else if (failCount > 0) {
      notifyToast(QStringLiteral("%1 succeeded, %2 failed").arg(okCount).arg(failCount),
                  EngineToastTone::Warning, 3600);
    } else if (cancelCount > 0 && okCount == 0) {
      notifyToast(QStringLiteral("Transfer cancelled"), EngineToastTone::Neutral, 2000);
    } else if (okCount > 0) {
      notifyToast(job->detail, EngineToastTone::Success, 2400);
    }
  });

  if (!svc->start(std::move(req))) {
    job->active = false;
    job->failed = true;
    job->detail = QStringLiteral("Could not start transfer");
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not start transfer"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::trashPaths(const std::vector<QString>& paths) {
  if (paths.empty()) return;
  std::vector<luciole::Location> locs;
  locs.reserve(paths.size());
  for (const QString& p : paths) locs.push_back(locationFromPathOrUri(p));

  auto svc = std::make_shared<luciole::TrashService>();
  auto job = addJob(paths.size() == 1 ? QStringLiteral("Moving to Trash")
                                      : QStringLiteral("Moving %1 items to Trash").arg(paths.size()));
  job->service = svc;
  job->fraction = 0.25;

  svc->setChangedCallback([this, alive = m_alive, job, svc]() {
    if (!*alive) return;
    const auto& snap = svc->snapshot();
    if (snap.status == luciole::TrashStatus::Ready && svc->canTrash()) {
      svc->trash();
      job->fraction = 0.6;
      syncJobSummary();
      return;
    }
    if (svc->busy()) {
      syncJobSummary();
      return;
    }

    int trashed = 0;
    std::vector<luciole::DirectoryEntry> fallbackCandidates;
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    for (const auto& r : snap.results) {
      if (r.outcome == luciole::TrashOutcome::Trashed) {
        ++trashed;
      } else {
        if (r.deletionCandidate) fallbackCandidates.push_back(*r.deletionCandidate);
        if (errMsg.isEmpty() && r.error && !r.error->message.empty()) {
          errMsg = QString::fromStdString(r.error->message);
        }
      }
    }

    auto receipt = svc->takeReceipt();
    if (receipt) pushHistory(receipt);

    job->active = false;
    job->cancellable = false;
    job->fraction = 1.0;
    job->succeeded = (trashed > 0 && fallbackCandidates.empty());
    job->failed = (trashed == 0 && !errMsg.isEmpty());
    job->detail = trashed > 0 ? QStringLiteral("Moved %1 item(s) to Trash").arg(trashed) : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();
    notifyReload();

    if (trashed > 0) {
      const QString msg = trashed == 1 ? QStringLiteral("Moved item to Trash")
                                       : QStringLiteral("Moved %1 items to Trash").arg(trashed);
      if (receipt) {
        notifyToast(msg, EngineToastTone::Neutral, 4800, QStringLiteral("Undo"), [this, alive]() {
          if (*alive) undo();
        });
      } else {
        notifyToast(msg, EngineToastTone::Neutral, 2800);
      }
    }
    if (!fallbackCandidates.empty() && m_cb.onTrashlessFallback) {
      m_cb.onTrashlessFallback(std::move(fallbackCandidates), errMsg);
    } else if (trashed == 0 && !errMsg.isEmpty()) {
      notifyToast(errMsg, EngineToastTone::Danger, 3600);
    }
  });

  if (!svc->prepare(std::move(locs))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not move items to Trash"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::restoreTrashEntries(std::vector<luciole::DirectoryEntry> entries) {
  if (entries.empty()) return;
  auto svc = std::make_shared<luciole::RestoreService>();
  auto job = addJob(entries.size() == 1 ? QStringLiteral("Restoring item")
                                        : QStringLiteral("Restoring %1 items").arg(entries.size()));
  job->service = svc;

  svc->setChangedCallback([this, alive = m_alive, job, svc]() {
    if (!*alive) return;
    if (auto conflict = svc->conflict()) {
      const bool allowReplace = !conflict->involvesFolder();
      showConflictOnce(conflict->id, *conflict, allowReplace,
                       [svc, cid = conflict->id](luciole::TransferConflictChoice ch, bool) {
                         svc->resolve(cid, ch);
                       });
    }
    if (svc->busy()) {
      const std::size_t tot = svc->total();
      const std::size_t done = svc->completed();
      job->fraction = tot > 0 ? std::clamp(static_cast<double>(done) / static_cast<double>(tot), 0.08, 0.99) : 0.25;
      job->detail = QStringLiteral("%1 of %2").arg(done).arg(tot);
      syncJobSummary();
      return;
    }

    int restored = 0;
    QString lastDest;
    QString errMsg;
    for (const auto& r : svc->results()) {
      if (r.outcome == luciole::RestoreOutcome::Restored) {
        ++restored;
        if (r.destination) lastDest = localPathFromLocation(*r.destination);
      } else if (r.error && !r.error->message.empty() && errMsg.isEmpty()) {
        errMsg = QString::fromStdString(r.error->message);
      }
    }

    job->active = false;
    job->cancellable = false;
    job->fraction = 1.0;
    job->succeeded = (restored > 0 && errMsg.isEmpty());
    job->failed = (restored == 0 && !errMsg.isEmpty());
    job->detail = restored > 0 ? QStringLiteral("Restored %1 item(s)").arg(restored) : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();
    notifyReload(lastDest);

    if (restored > 0) {
      notifyToast(restored == 1 ? QStringLiteral("Restored item from Trash")
                                : QStringLiteral("Restored %1 items from Trash").arg(restored),
                  EngineToastTone::Success, 2600);
    } else if (!errMsg.isEmpty()) {
      notifyToast(errMsg, EngineToastTone::Danger, 3600);
    }
  });

  if (!svc->start(std::move(entries))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not restore selected items"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::emptyTrash() {
  auto svc = std::make_shared<luciole::EmptyTrashService>();
  auto job = addJob(QStringLiteral("Emptying Trash"));
  job->service = svc;
  job->fraction = 0.25;

  svc->setChangedCallback([this, alive = m_alive, job, svc]() {
    if (!*alive) return;
    const auto& snap = svc->snapshot();
    if (snap.status == luciole::EmptyTrashStatus::Ready && svc->canEmpty()) {
      svc->empty();
      job->fraction = 0.6;
      syncJobSummary();
      return;
    }
    if (svc->busy()) {
      syncJobSummary();
      return;
    }

    const bool ok = (snap.status == luciole::EmptyTrashStatus::Finished && !snap.error.has_value());
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    job->active = false;
    job->cancellable = false;
    job->fraction = 1.0;
    job->succeeded = ok;
    job->failed = !ok;
    job->detail = ok ? QStringLiteral("Trash emptied") : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    clearTrashHistory();
    trimFinishedJobs();
    syncJobSummary();
    notifyReload();

    notifyToast(ok ? QStringLiteral("Trash emptied")
                   : (errMsg.isEmpty() ? QStringLiteral("Some Trash items could not be deleted") : errMsg),
                ok ? EngineToastTone::Neutral : EngineToastTone::Warning, 2800);
  });

  if (!svc->prepare()) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not empty Trash"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::permanentDeleteEntries(std::vector<luciole::DirectoryEntry> entries) {
  if (entries.empty()) return;
  auto svc = std::make_shared<luciole::EmptyTrashService>();
  auto job = addJob(entries.size() == 1 ? QStringLiteral("Deleting item")
                                        : QStringLiteral("Deleting %1 items").arg(entries.size()));
  job->service = svc;
  job->fraction = 0.35;

  svc->setChangedCallback([this, alive = m_alive, job, svc]() {
    if (!*alive) return;
    if (svc->busy()) {
      syncJobSummary();
      return;
    }

    const auto& snap = svc->snapshot();
    int deleted = 0;
    int failed = 0;
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    for (const auto& r : snap.results) {
      if (r.outcome == luciole::EmptyTrashOutcome::Deleted) ++deleted;
      else if (r.outcome == luciole::EmptyTrashOutcome::Failed || r.outcome == luciole::EmptyTrashOutcome::Unconfirmed) {
        ++failed;
        if (errMsg.isEmpty() && r.error && !r.error->message.empty()) {
          errMsg = QString::fromStdString(r.error->message);
        }
      }
    }

    job->active = false;
    job->cancellable = false;
    job->fraction = 1.0;
    job->succeeded = (deleted > 0 && failed == 0);
    job->failed = (failed > 0);
    job->detail = failed > 0 ? QStringLiteral("Deleted %1, %2 failed").arg(deleted).arg(failed)
                             : QStringLiteral("Deleted %1 item(s)").arg(deleted);
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();
    notifyReload();

    if (failed > 0 && deleted == 0) {
      notifyToast(errMsg.isEmpty() ? QStringLiteral("Permanent delete failed") : errMsg,
                  EngineToastTone::Danger, 3800);
    } else if (failed > 0) {
      notifyToast(QStringLiteral("Deleted %1 item(s), %2 failed").arg(deleted).arg(failed),
                  EngineToastTone::Warning, 3400);
    } else if (deleted > 0) {
      notifyToast(QStringLiteral("Deleted %1 item(s) permanently").arg(deleted), EngineToastTone::Neutral, 2200);
    }
  });

  if (!svc->deleteSelection(std::move(entries))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not start permanent delete"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::renameSingle(const QString& oldPath, const QString& newName) {
  if (oldPath.isEmpty() || newName.isEmpty()) return;
  auto svc = std::make_shared<luciole::RenameService>();
  auto job = addJob(QStringLiteral("Renaming to %1").arg(newName));
  job->service = svc;
  job->cancellable = false;
  const std::string targetName = QFile::encodeName(newName).toStdString();

  svc->setChangedCallback([this, alive = m_alive, job, svc, targetName]() {
    if (!*alive) return;
    const auto& snap = svc->snapshot();
    if (snap.status == luciole::RenameStatus::Ready && svc->canRename()) {
      svc->rename(targetName);
      return;
    }
    if (svc->busy()) return;

    const bool ok = (snap.status == luciole::RenameStatus::Succeeded);
    QString destPath = snap.destination ? localPathFromLocation(*snap.destination) : QString();
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    if (auto receipt = svc->takeReceipt()) pushHistory(std::move(receipt));

    job->active = false;
    job->fraction = 1.0;
    job->succeeded = ok;
    job->failed = !ok;
    job->detail = ok ? QStringLiteral("Renamed") : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();

    if (ok) notifyReload(destPath);
    else if (!errMsg.isEmpty()) notifyToast(errMsg, EngineToastTone::Danger, 3400);
  });

  if (!svc->prepare(locationFromPathOrUri(oldPath))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not prepare rename"), EngineToastTone::Danger, 2600);
  }
}

void FileEngine::createFolder(const QString& parentDir, const QString& name) {
  if (parentDir.isEmpty() || name.isEmpty()) return;
  auto svc = std::make_shared<luciole::CreateService>();
  auto job = addJob(QStringLiteral("Creating folder %1").arg(name));
  job->service = svc;
  job->cancellable = false;
  const std::string targetName = QFile::encodeName(name).toStdString();

  svc->setChangedCallback([this, alive = m_alive, job, svc, targetName]() {
    if (!*alive) return;
    const auto& snap = svc->snapshot();
    if (snap.status == luciole::CreateStatus::Ready && svc->canCreate()) {
      svc->create(targetName);
      return;
    }
    if (svc->busy()) return;

    const bool ok = (snap.status == luciole::CreateStatus::Succeeded);
    QString destPath = snap.destination ? localPathFromLocation(*snap.destination) : QString();
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    if (auto receipt = svc->takeReceipt()) pushHistory(std::move(receipt));

    job->active = false;
    job->fraction = 1.0;
    job->succeeded = ok;
    job->failed = !ok;
    job->detail = ok ? QStringLiteral("Created") : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();

    if (ok) notifyReload(destPath);
    else notifyToast(errMsg.isEmpty() ? QStringLiteral("Could not create folder") : errMsg,
                     EngineToastTone::Danger, 3200);
  });

  if (!svc->prepare(locationFromPathOrUri(parentDir), luciole::CreateKind::Folder)) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not create folder"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::createEmptyFile(const QString& parentDir, const QString& name) {
  if (parentDir.isEmpty() || name.isEmpty()) return;
  auto svc = std::make_shared<luciole::CreateService>();
  auto job = addJob(QStringLiteral("Creating %1").arg(name));
  job->service = svc;
  job->cancellable = false;
  const std::string targetName = QFile::encodeName(name).toStdString();

  svc->setChangedCallback([this, alive = m_alive, job, svc, targetName]() {
    if (!*alive) return;
    const auto& snap = svc->snapshot();
    if (snap.status == luciole::CreateStatus::Ready && svc->canCreate()) {
      svc->create(targetName);
      return;
    }
    if (svc->busy()) return;

    const bool ok = (snap.status == luciole::CreateStatus::Succeeded);
    QString destPath = snap.destination ? localPathFromLocation(*snap.destination) : QString();
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    if (auto receipt = svc->takeReceipt()) pushHistory(std::move(receipt));

    job->active = false;
    job->fraction = 1.0;
    job->succeeded = ok;
    job->failed = !ok;
    job->detail = ok ? QStringLiteral("Created") : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();

    if (ok) notifyReload(destPath);
    else notifyToast(errMsg.isEmpty() ? QStringLiteral("Could not create file") : errMsg,
                     EngineToastTone::Danger, 3200);
  });

  if (!svc->prepare(locationFromPathOrUri(parentDir), luciole::CreateKind::EmptyFile)) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not create file"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::createFromTemplate(const QString& parentDir, luciole::DocumentTemplate tpl, const QString& name) {
  if (parentDir.isEmpty() || name.isEmpty()) return;
  auto svc = std::make_shared<luciole::CreateService>();
  auto job = addJob(QStringLiteral("Creating %1").arg(name));
  job->service = svc;
  job->cancellable = false;
  const std::string targetName = QFile::encodeName(name).toStdString();

  svc->setChangedCallback([this, alive = m_alive, job, svc, targetName]() {
    if (!*alive) return;
    const auto& snap = svc->snapshot();
    if (snap.status == luciole::CreateStatus::Ready && svc->canCreate()) {
      svc->create(targetName);
      return;
    }
    if (svc->busy()) return;

    const bool ok = (snap.status == luciole::CreateStatus::Succeeded);
    QString destPath = snap.destination ? localPathFromLocation(*snap.destination) : QString();
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    if (auto receipt = svc->takeReceipt()) pushHistory(std::move(receipt));

    job->active = false;
    job->fraction = 1.0;
    job->succeeded = ok;
    job->failed = !ok;
    job->detail = ok ? QStringLiteral("Created") : errMsg;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();

    if (ok) {
      notifyReload(destPath);
      notifyToast(QStringLiteral("Created “%1”").arg(QFileInfo(destPath).fileName()), EngineToastTone::Success, 2000);
    } else {
      notifyToast(errMsg.isEmpty() ? QStringLiteral("Could not create document") : errMsg,
                  EngineToastTone::Danger, 3200);
    }
  });

  if (!svc->prepareTemplate(locationFromPathOrUri(parentDir), std::move(tpl))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not prepare template"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::createSymlinks(const QString& parentDir, const std::vector<QString>& sources) {
  if (parentDir.isEmpty() || sources.empty()) return;

  std::vector<luciole::Location> srcLocs;
  srcLocs.reserve(sources.size());
  for (const QString& s : sources) srcLocs.push_back(locationFromPathOrUri(s));
  luciole::TransferRequest req{
      .sources = std::move(srcLocs),
      .destination = locationFromPathOrUri(parentDir),
      .action = luciole::TransferAction::Link,
      .allowMerge = true,
  };

  auto svc = std::make_shared<luciole::TransferService>();
  svc->useOperationHistory();
  auto job = addJob(sources.size() == 1 ? QStringLiteral("Creating symlink")
                                        : QStringLiteral("Creating %1 symlinks").arg(sources.size()));
  job->service = svc;

  svc->setChangedCallback([this, alive = m_alive, job, svc]() {
    if (!*alive) return;
    if (auto conflict = svc->conflict()) {
      showConflictOnce(conflict->id, *conflict, /*allowReplace=*/true,
                       [svc, cid = conflict->id](luciole::TransferConflictChoice ch, bool all) {
                         svc->resolve(cid, ch, all);
                       });
    }
    if (svc->busy()) {
      syncJobSummary();
      return;
    }

    int linked = 0;
    for (const auto& r : svc->results()) {
      if (r.outcome == luciole::TransferOutcome::Linked) ++linked;
    }
    if (auto cr = svc->takeCopyReceipt()) pushHistory(std::move(cr));
    const QString sel = lastSucceededDest(svc->results());
    const QString err = firstTransferError(svc->results());

    job->active = false;
    job->cancellable = false;
    job->fraction = 1.0;
    job->succeeded = (linked > 0);
    job->failed = (linked == 0 && !err.isEmpty());
    job->detail = linked > 0 ? QStringLiteral("Created %1 link(s)").arg(linked) : err;
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();
    notifyReload(sel);

    if (linked > 0) {
      notifyToast(linked == 1 ? QStringLiteral("Created symbolic link")
                              : QStringLiteral("Created %1 symbolic links").arg(linked),
                  EngineToastTone::Success, 2000);
    } else if (!err.isEmpty()) {
      notifyToast(err, EngineToastTone::Danger, 3200);
    }
  });

  if (!svc->start(std::move(req))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not create symbolic link"), EngineToastTone::Danger, 2800);
  }
}

void FileEngine::extractArchive(const QString& archivePath, const QString& destParent,
                                std::vector<std::string> selected) {
  if (archivePath.isEmpty() || destParent.isEmpty()) return;

  const luciole::Location srcLoc = locationFromPathOrUri(archivePath);
  const luciole::Location parentLoc = locationFromPathOrUri(destParent);
  const std::string folderName = luciole::archiveFolderName(srcLoc);
  const luciole::Location destFolder = parentLoc.child(folderName);

  auto svc = std::make_shared<luciole::ArchiveService>();
  const QString archiveName = QFileInfo(archivePath).fileName();
  auto job = addJob(QStringLiteral("Extracting %1").arg(archiveName));
  job->service = svc;

  svc->setChangedCallback([this, alive = m_alive, job, svc, archiveName]() {
    if (!*alive) return;
    if (auto conflict = svc->conflict()) {
      const bool allowReplace = !conflict->involvesFolder();
      showConflictOnce(conflict->id, *conflict, allowReplace,
                       [svc, cid = conflict->id](luciole::TransferConflictChoice ch, bool) {
                         svc->resolve(cid, ch);
                       });
    }
    if (auto pwReq = svc->passwordRequest()) {
      showPasswordOnce(pwReq->id, *pwReq, [svc, pid = pwReq->id](std::optional<QString> pwd) {
        if (pwd) svc->providePassword(pid, pwd->toStdString());
        else svc->cancel();
      });
    }
    if (auto linkReq = svc->linkRequest()) {
      showArchiveLinksOnce(linkReq->id, linkReq,
                           [svc, lid = linkReq->id](std::optional<luciole::ArchiveLinkChoice> choice) {
                             if (choice) svc->resolveLinks(lid, *choice);
                             else svc->cancel();
                           });
    }
    if (svc->busy()) {
      const std::uint64_t tb = svc->totalBytes();
      const std::size_t ti = svc->totalItems();
      if (tb > 0) job->fraction = std::clamp(static_cast<double>(svc->bytes()) / static_cast<double>(tb), 0.05, 0.99);
      else if (ti > 0) job->fraction = std::clamp(static_cast<double>(svc->completedItems()) / static_cast<double>(ti), 0.05, 0.99);
      const auto phase = svc->phase();
      job->detail = (phase == luciole::ArchivePhase::WaitingPassword)
          ? QStringLiteral("Waiting for password…")
          : (phase == luciole::ArchivePhase::WaitingLinks
                 ? QStringLiteral("Waiting for link review…")
                 : (tb > 0 ? QStringLiteral("%1 / %2").arg(formatBytes(static_cast<qint64>(svc->bytes())),
                                                           formatBytes(static_cast<qint64>(tb)))
                           : QStringLiteral("Extracting…")));
      syncJobSummary();
      return;
    }

    const auto err = svc->error();
    const QString sel = lastSucceededDest(svc->results());
    job->active = false;
    job->cancellable = false;
    job->fraction = !err ? 1.0 : job->fraction;
    job->succeeded = !err;
    job->failed = err && err->kind != luciole::FileErrorKind::Cancelled;
    job->detail = !err ? QStringLiteral("Extracted")
                       : (err->kind == luciole::FileErrorKind::Cancelled ? QStringLiteral("Cancelled")
                                                                         : QString::fromStdString(err->message));
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();
    notifyReload(sel);

    if (!err) {
      notifyToast(sel.isEmpty() ? QStringLiteral("Extracted %1").arg(archiveName)
                                : QStringLiteral("Extracted to %1").arg(QFileInfo(sel).fileName()),
                  EngineToastTone::Success, 2600);
    } else if (err->kind != luciole::FileErrorKind::Cancelled) {
      notifyToast(QString::fromStdString(err->message), EngineToastTone::Danger, 3800);
    } else {
      notifyToast(QStringLiteral("Extraction cancelled"), EngineToastTone::Neutral, 2000);
    }
  });

  if (!svc->extract(srcLoc, destFolder, std::move(selected))) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not extract %1").arg(archiveName), EngineToastTone::Danger, 3200);
    return;
  }
  notifyToast(QStringLiteral("Extracting %1…").arg(archiveName), EngineToastTone::Neutral, 1800);
}

void FileEngine::compressItems(const std::vector<QString>& sources, const QString& archiveFilePath,
                               luciole::ArchiveFormat format, const QString& password) {
  if (sources.empty() || archiveFilePath.isEmpty()) return;

  std::vector<luciole::Location> locs;
  locs.reserve(sources.size());
  for (const QString& s : sources) locs.push_back(locationFromPathOrUri(s));
  const luciole::Location dstLoc = locationFromPathOrUri(archiveFilePath);

  auto svc = std::make_shared<luciole::ArchiveService>();
  const QString archiveName = QFileInfo(archiveFilePath).fileName();
  auto job = addJob(QStringLiteral("Compressing %1").arg(archiveName));
  job->service = svc;

  svc->setChangedCallback([this, alive = m_alive, job, svc, archiveFilePath, archiveName]() {
    if (!*alive) return;
    if (auto conflict = svc->conflict()) {
      const bool allowReplace = !conflict->involvesFolder();
      showConflictOnce(conflict->id, *conflict, allowReplace,
                       [svc, cid = conflict->id](luciole::TransferConflictChoice ch, bool) {
                         svc->resolve(cid, ch);
                       });
    }
    if (svc->busy()) {
      const std::uint64_t tb = svc->totalBytes();
      if (tb > 0) job->fraction = std::clamp(static_cast<double>(svc->bytes()) / static_cast<double>(tb), 0.05, 0.99);
      job->detail = tb > 0 ? QStringLiteral("%1 / %2").arg(formatBytes(static_cast<qint64>(svc->bytes())),
                                                           formatBytes(static_cast<qint64>(tb)))
                           : QStringLiteral("Compressing…");
      syncJobSummary();
      return;
    }

    const auto err = svc->error();
    const QString sel = lastSucceededDest(svc->results());
    job->active = false;
    job->cancellable = false;
    job->fraction = !err ? 1.0 : job->fraction;
    job->succeeded = !err;
    job->failed = err && err->kind != luciole::FileErrorKind::Cancelled;
    job->detail = !err ? QStringLiteral("Created")
                       : (err->kind == luciole::FileErrorKind::Cancelled ? QStringLiteral("Cancelled")
                                                                         : QString::fromStdString(err->message));
    svc->setChangedCallback({});
    job->service = std::monostate{};
    trimFinishedJobs();
    syncJobSummary();
    notifyReload(sel.isEmpty() ? archiveFilePath : sel);

    if (!err) {
      notifyToast(QStringLiteral("Created %1").arg(archiveName), EngineToastTone::Success, 2600);
    } else if (err->kind != luciole::FileErrorKind::Cancelled) {
      notifyToast(QString::fromStdString(err->message), EngineToastTone::Danger, 3800);
    } else {
      notifyToast(QStringLiteral("Compression cancelled"), EngineToastTone::Neutral, 2000);
    }
  });

  if (!svc->compress(std::move(locs), dstLoc, format, luciole::ArchiveCompressionLevel::Balanced,
                     password.toStdString())) {
    job->active = false;
    job->failed = true;
    job->service = std::monostate{};
    syncJobSummary();
    notifyToast(QStringLiteral("Could not create archive"), EngineToastTone::Danger, 3200);
    return;
  }
  notifyToast(QStringLiteral("Creating %1…").arg(archiveName), EngineToastTone::Neutral, 1800);
}

void FileEngine::setExecutableBit(const QString& path, bool executable, std::function<void(bool ok, QString err)> done) {
  auto svc = std::make_shared<luciole::PermissionService>();
  m_perm = svc;
  auto applied = std::make_shared<bool>(false);

  svc->setChangedCallback([this, alive = m_alive, svc, executable, applied, done = std::move(done)]() {
    if (!*alive || m_perm != svc) return;
    const auto& snap = svc->snapshot();
    if (snap.phase == luciole::PermissionPhase::Ready && !*applied && snap.info) {
      *applied = true;
      std::uint32_t mode = snap.info->mode;
      if (executable) {
        mode |= 0100U;
        if (mode & 0040U) mode |= 0010U;
        if (mode & 0004U) mode |= 0001U;
      } else {
        mode &= ~0111U;
      }
      luciole::PermissionEdit edit;
      edit.mode = mode;
      edit.mask = 0111U;
      svc->apply(edit);
      return;
    }
    if (svc->busy()) return;

    const bool ok = snap.applied && !snap.failed();
    QString errMsg = snap.error ? QString::fromStdString(snap.error->message) : QString();
    m_perm.reset();
    if (done) done(ok, errMsg);
  });

  if (!svc->prepare(makeNativeEntry(path))) {
    m_perm.reset();
    if (done) done(false, QStringLiteral("Could not inspect file permissions"));
  }
}

void FileEngine::loadTemplates(std::function<void(luciole::TemplateListing)> done) {
  if (!m_templates) m_templates = std::make_unique<luciole::TemplateCatalog>();
  m_templates->load([alive = m_alive, done = std::move(done)](luciole::TemplateListing listing) {
    if (*alive && done) done(std::move(listing));
  });
}

// Proof-Based Undo / Redo History

void FileEngine::pushHistory(HistoryReceipt receipt) {
  if (m_undoStack.size() >= 32) m_undoStack.erase(m_undoStack.begin());
  m_undoStack.push_back({std::move(receipt), false});
  m_redoStack.clear();
}

void FileEngine::recordBatchRenameReceipt(std::shared_ptr<const luciole::BatchRenameReceipt> receipt) {
  if (receipt) pushHistory(std::move(receipt));
}

void FileEngine::clearTrashHistory() {
  auto isTrash = [](const HistorySlot& s) {
    return std::holds_alternative<std::shared_ptr<const luciole::TrashReceipt>>(s.receipt);
  };
  std::erase_if(m_undoStack, isTrash);
  std::erase_if(m_redoStack, isTrash);
}

bool FileEngine::canUndo() const { return !m_undoStack.empty() && !busy(); }
bool FileEngine::canRedo() const { return !m_redoStack.empty() && !busy(); }

void FileEngine::undo() {
  if (busy()) {
    notifyToast(QStringLiteral("Wait for active operations to finish"), EngineToastTone::Neutral, 1800);
    return;
  }
  if (m_undoStack.empty()) {
    notifyToast(QStringLiteral("Nothing to undo"), EngineToastTone::Neutral, 1600);
    return;
  }
  HistorySlot slot = std::move(m_undoStack.back());
  m_undoStack.pop_back();
  replaySlot(std::move(slot), false);
}

void FileEngine::redo() {
  if (busy()) {
    notifyToast(QStringLiteral("Wait for active operations to finish"), EngineToastTone::Neutral, 1800);
    return;
  }
  if (m_redoStack.empty()) {
    notifyToast(QStringLiteral("Nothing to redo"), EngineToastTone::Neutral, 1600);
    return;
  }
  HistorySlot slot = std::move(m_redoStack.back());
  m_redoStack.pop_back();
  replaySlot(std::move(slot), true);
}

void FileEngine::replaySlot(HistorySlot slot, bool isRedo) {
  const QString verb = isRedo ? QStringLiteral("Redid action") : QStringLiteral("Undid last action");
  const QString failVerb = isRedo ? QStringLiteral("Could not redo action") : QStringLiteral("Could not undo action");

  std::visit(
      [&](auto&& receipt) {
        using T = std::decay_t<decltype(receipt)>;
        if constexpr (std::is_same_v<T, std::shared_ptr<const luciole::MoveReceipt>>) {
          auto svc = std::make_shared<luciole::TransferService>();
          svc->useOperationHistory();
          auto job = addJob(isRedo ? QStringLiteral("Redoing move") : QStringLiteral("Undoing move"));
          job->service = svc;
          svc->setChangedCallback([this, alive = m_alive, job, svc, isRedo, verb, failVerb]() {
            if (!*alive) return;
            if (svc->busy()) {
              updateTransferJobFields(*job, *svc, true);
              syncJobSummary();
              return;
            }
            auto nextReceipt = svc->takeReceipt();
            const QString err = firstTransferError(svc->results());
            const QString sel = lastSucceededDest(svc->results());
            job->active = false;
            job->cancellable = false;
            job->fraction = 1.0;
            job->succeeded = (nextReceipt != nullptr);
            job->failed = !job->succeeded;
            job->detail = job->succeeded ? verb : (err.isEmpty() ? failVerb : err);
            svc->setChangedCallback({});
            job->service = std::monostate{};
            trimFinishedJobs();
            syncJobSummary();
            notifyReload(sel);
            if (nextReceipt) {
              (isRedo ? m_undoStack : m_redoStack).push_back({std::move(nextReceipt), !isRedo});
              notifyToast(verb, EngineToastTone::Neutral, 2000);
            } else {
              notifyToast(err.isEmpty() ? failVerb : err, EngineToastTone::Warning, 3400);
            }
          });
          if (!svc->replay(receipt)) {
            job->active = false;
            job->failed = true;
            job->service = std::monostate{};
            syncJobSummary();
            notifyToast(failVerb, EngineToastTone::Warning, 2800);
          }
        } else if constexpr (std::is_same_v<T, std::shared_ptr<const luciole::CopyReceipt>>) {
          auto svc = std::make_shared<luciole::TransferService>();
          svc->useOperationHistory();
          auto job = addJob(isRedo ? QStringLiteral("Redoing copy") : QStringLiteral("Undoing copy"));
          job->service = svc;
          svc->setChangedCallback([this, alive = m_alive, job, svc, isRedo, verb, failVerb]() {
            if (!*alive) return;
            if (svc->busy()) {
              updateTransferJobFields(*job, *svc, false);
              syncJobSummary();
              return;
            }
            auto nextReceipt = svc->takeCopyReceipt();
            const QString err = firstTransferError(svc->results());
            const QString sel = lastSucceededDest(svc->results());
            job->active = false;
            job->cancellable = false;
            job->fraction = 1.0;
            job->succeeded = (nextReceipt != nullptr);
            job->failed = !job->succeeded;
            job->detail = job->succeeded ? verb : (err.isEmpty() ? failVerb : err);
            svc->setChangedCallback({});
            job->service = std::monostate{};
            trimFinishedJobs();
            syncJobSummary();
            notifyReload(sel);
            if (nextReceipt) {
              (isRedo ? m_undoStack : m_redoStack).push_back({std::move(nextReceipt), !isRedo});
              notifyToast(verb, EngineToastTone::Neutral, 2000);
            } else {
              notifyToast(err.isEmpty() ? failVerb : err, EngineToastTone::Warning, 3400);
            }
          });
          if (!svc->replayCopy(receipt)) {
            job->active = false;
            job->failed = true;
            job->service = std::monostate{};
            syncJobSummary();
            notifyToast(failVerb, EngineToastTone::Warning, 2800);
          }
        } else if constexpr (std::is_same_v<T, std::shared_ptr<const luciole::TrashReceipt>>) {
          auto svc = std::make_shared<luciole::TrashService>();
          auto job = addJob(isRedo ? QStringLiteral("Redoing Trash") : QStringLiteral("Restoring from Trash"));
          job->service = svc;
          svc->setChangedCallback([this, alive = m_alive, job, svc, isRedo, verb, failVerb]() {
            if (!*alive) return;
            if (svc->busy()) {
              syncJobSummary();
              return;
            }
            const auto& snap = svc->snapshot();
            auto nextReceipt = svc->takeReceipt();
            QString err = snap.error ? QString::fromStdString(snap.error->message) : QString();
            job->active = false;
            job->cancellable = false;
            job->fraction = 1.0;
            job->succeeded = (snap.status == luciole::TrashStatus::Finished && nextReceipt != nullptr);
            job->failed = !job->succeeded;
            job->detail = job->succeeded ? verb : (err.isEmpty() ? failVerb : err);
            svc->setChangedCallback({});
            job->service = std::monostate{};
            trimFinishedJobs();
            syncJobSummary();
            notifyReload();
            if (job->succeeded) {
              (isRedo ? m_undoStack : m_redoStack).push_back({std::move(nextReceipt), !isRedo});
              notifyToast(verb, EngineToastTone::Neutral, 2200);
            } else {
              notifyToast(err.isEmpty() ? failVerb : err, EngineToastTone::Warning, 3400);
            }
          });
          if (!svc->replay(receipt)) {
            job->active = false;
            job->failed = true;
            job->service = std::monostate{};
            syncJobSummary();
            notifyToast(failVerb, EngineToastTone::Warning, 2800);
          }
        } else if constexpr (std::is_same_v<T, std::shared_ptr<const luciole::RenameReceipt>>) {
          auto svc = std::make_shared<luciole::RenameService>();
          auto job = addJob(isRedo ? QStringLiteral("Redoing rename") : QStringLiteral("Undoing rename"));
          job->service = svc;
          job->cancellable = false;
          svc->setChangedCallback([this, alive = m_alive, job, svc, isRedo, verb, failVerb]() {
            if (!*alive) return;
            if (svc->busy()) return;
            const auto& snap = svc->snapshot();
            auto nextReceipt = svc->takeReceipt();
            QString sel = snap.destination ? localPathFromLocation(*snap.destination) : QString();
            QString err = snap.error ? QString::fromStdString(snap.error->message) : QString();
            job->active = false;
            job->fraction = 1.0;
            job->succeeded = (snap.status == luciole::RenameStatus::Succeeded && nextReceipt != nullptr);
            job->failed = !job->succeeded;
            job->detail = job->succeeded ? verb : (err.isEmpty() ? failVerb : err);
            svc->setChangedCallback({});
            job->service = std::monostate{};
            trimFinishedJobs();
            syncJobSummary();
            notifyReload(sel);
            if (job->succeeded) {
              (isRedo ? m_undoStack : m_redoStack).push_back({std::move(nextReceipt), !isRedo});
              notifyToast(verb, EngineToastTone::Neutral, 2000);
            } else {
              notifyToast(err.isEmpty() ? failVerb : err, EngineToastTone::Warning, 3400);
            }
          });
          if (!svc->replay(receipt)) {
            job->active = false;
            job->failed = true;
            job->service = std::monostate{};
            syncJobSummary();
            notifyToast(failVerb, EngineToastTone::Warning, 2800);
          }
        } else if constexpr (std::is_same_v<T, std::shared_ptr<const luciole::BatchRenameReceipt>>) {
          auto svc = std::make_shared<luciole::BatchRenameService>();
          auto job = addJob(isRedo ? QStringLiteral("Redoing batch rename") : QStringLiteral("Undoing batch rename"));
          job->service = svc;
          job->cancellable = false;
          svc->setChangedCallback([this, alive = m_alive, job, svc, isRedo, verb, failVerb]() {
            if (!*alive) return;
            if (svc->busy()) return;
            const auto& snap = svc->snapshot();
            auto nextReceipt = svc->takeReceipt();
            QString err = snap.error ? QString::fromStdString(snap.error->message) : QString();
            job->active = false;
            job->fraction = 1.0;
            job->succeeded = (snap.phase == luciole::BatchRenamePhase::Finished && nextReceipt != nullptr);
            job->failed = !job->succeeded;
            job->detail = job->succeeded ? verb : (err.isEmpty() ? failVerb : err);
            svc->setChangedCallback({});
            job->service = std::monostate{};
            trimFinishedJobs();
            syncJobSummary();
            notifyReload();
            if (job->succeeded) {
              (isRedo ? m_undoStack : m_redoStack).push_back({std::move(nextReceipt), !isRedo});
              notifyToast(verb, EngineToastTone::Neutral, 2000);
            } else {
              notifyToast(err.isEmpty() ? failVerb : err, EngineToastTone::Warning, 3400);
            }
          });
          if (!svc->replay(receipt)) {
            job->active = false;
            job->failed = true;
            job->service = std::monostate{};
            syncJobSummary();
            notifyToast(failVerb, EngineToastTone::Warning, 2800);
          }
        } else if constexpr (std::is_same_v<T, std::shared_ptr<const luciole::CreateReceipt>>) {
          auto svc = std::make_shared<luciole::CreateService>();
          auto job = addJob(isRedo ? QStringLiteral("Redoing create") : QStringLiteral("Undoing create"));
          job->service = svc;
          job->cancellable = false;
          svc->setChangedCallback([this, alive = m_alive, job, svc, isRedo, verb, failVerb]() {
            if (!*alive) return;
            if (svc->busy()) return;
            const auto& snap = svc->snapshot();
            auto nextReceipt = svc->takeReceipt();
            QString sel = snap.destination ? localPathFromLocation(*snap.destination) : QString();
            QString err = snap.error ? QString::fromStdString(snap.error->message) : QString();
            job->active = false;
            job->fraction = 1.0;
            job->succeeded = (snap.status == luciole::CreateStatus::Succeeded && nextReceipt != nullptr);
            job->failed = !job->succeeded;
            job->detail = job->succeeded ? verb : (err.isEmpty() ? failVerb : err);
            svc->setChangedCallback({});
            job->service = std::monostate{};
            trimFinishedJobs();
            syncJobSummary();
            notifyReload(sel);
            if (job->succeeded) {
              (isRedo ? m_undoStack : m_redoStack).push_back({std::move(nextReceipt), !isRedo});
              notifyToast(verb, EngineToastTone::Neutral, 2000);
            } else {
              notifyToast(err.isEmpty() ? failVerb : err, EngineToastTone::Warning, 3400);
            }
          });
          if (!svc->replay(receipt)) {
            job->active = false;
            job->failed = true;
            job->service = std::monostate{};
            syncJobSummary();
            notifyToast(failVerb, EngineToastTone::Warning, 2800);
          }
        }
      },
      slot.receipt);
}

// Multi-Job Controls & Lifecycle

std::vector<JobActivityView> FileEngine::jobActivities() const {
  std::vector<JobActivityView> out;
  out.reserve(m_jobs.size());
  // Newest first
  for (auto it = m_jobs.rbegin(); it != m_jobs.rend(); ++it) {
    const auto& j = *it;
    out.push_back({
        j->id,
        j->title,
        j->detail,
        j->report,
        j->fraction,
        j->active,
        j->pausable,
        j->paused,
        j->cancellable,
        j->retryable,
        j->failed,
        j->succeeded,
    });
  }
  return out;
}

int FileEngine::activeJobCount() const {
  int n = 0;
  for (const auto& j : m_jobs) {
    if (j->active) ++n;
  }
  return n;
}

void FileEngine::cancelJob(std::uint64_t id) {
  for (const auto& j : m_jobs) {
    if (j->id != id || !j->active) continue;
    std::visit(
        [](auto& svc) {
          using T = std::decay_t<decltype(svc)>;
          if constexpr (!std::is_same_v<T, std::monostate>) {
            if (svc) svc->cancel();
          }
        },
        j->service);
    notifyToast(QStringLiteral("Cancelling “%1”…").arg(j->title), EngineToastTone::Neutral, 1800);
    return;
  }
}

void FileEngine::togglePauseJob(std::uint64_t id) {
  for (const auto& j : m_jobs) {
    if (j->id != id || !j->active) continue;
    if (auto* t = std::get_if<std::shared_ptr<luciole::TransferService>>(&j->service); t && *t && (*t)->canPause()) {
      if ((*t)->paused()) (*t)->resume();
      else (*t)->pause();
      j->paused = (*t)->paused();
      syncJobSummary();
    }
    return;
  }
}

void FileEngine::retryFailedJob(std::uint64_t id) {
  for (const auto& j : m_jobs) {
    if (j->id != id || j->active || !j->retryable) continue;
    if (auto* t = std::get_if<std::shared_ptr<luciole::TransferService>>(&j->service); t && *t) {
      j->active = true;
      j->failed = false;
      j->retryable = false;
      j->cancellable = true;
      j->detail = QStringLiteral("Retrying failed items…");
      j->fraction = 0.1;
      if (!(*t)->retryFailed()) {
        j->active = false;
        j->failed = true;
        notifyToast(QStringLiteral("Nothing left to retry"), EngineToastTone::Neutral, 2000);
      }
      syncJobSummary();
    }
    return;
  }
}

void FileEngine::clearFinishedJobs() {
  std::erase_if(m_jobs, [](const auto& j) {
    if (j->active) return false;
    std::visit(
        [](auto& svc) {
          using T = std::decay_t<decltype(svc)>;
          if constexpr (!std::is_same_v<T, std::monostate>) {
            if (svc) svc->setChangedCallback({});
          }
        },
        j->service);
    return true;
  });
  syncJobSummary();
}

void FileEngine::cancelActive() {
  for (const auto& j : m_jobs) {
    if (j->active) cancelJob(j->id);
  }
}

void FileEngine::togglePauseActive() {
  for (const auto& j : m_jobs) {
    if (j->active && j->pausable) {
      togglePauseJob(j->id);
      return;
    }
  }
}

bool FileEngine::busy() const {
  return activeJobCount() > 0;
}

bool FileEngine::cleanupPendingOnMount(const QString& mountPath) const {
  if (mountPath.isEmpty()) return false;
  return luciole::transfer::cleanupPendingOn(locationFromLocalPath(mountPath));
}

void FileEngine::cancelJobsTouchingMount(const QString& /*mountPath*/) {
  cancelActive();
}

void FileEngine::shutdown() {
  *m_alive = false;
  if (m_templates) m_templates->cancel();
  if (m_mount && m_mount->active) {
    m_mount->active->setChangedCallback({});
    m_mount->active->cancel();
    m_mount->active.reset();
  }
  if (m_driveMonitor) {
    m_driveMonitor->setChangedCallback({});
    m_driveMonitor->setUsageChangedCallback({});
  }
  for (const auto& j : m_jobs) {
    std::visit(
        [](auto& svc) {
          using T = std::decay_t<decltype(svc)>;
          if constexpr (std::is_same_v<T, std::shared_ptr<luciole::TransferService>> ||
                        std::is_same_v<T, std::shared_ptr<luciole::ArchiveService>>) {
            if (svc) {
              svc->setChangedCallback({});
              svc->shutdown();
            }
          } else if constexpr (!std::is_same_v<T, std::monostate>) {
            if (svc) {
              svc->setChangedCallback({});
              svc->cancel();
            }
          }
        },
        j->service);
  }
  m_jobs.clear();
  if (m_perm) {
    m_perm->setChangedCallback({});
    m_perm->cancel();
    m_perm.reset();
  }
  m_undoStack.clear();
  m_redoStack.clear();
}

} // namespace lerp::files
