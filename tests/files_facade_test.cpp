#include "FileEngine.hpp"
#include "FilesShared.hpp"
#include "FileTypes.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace lerp::files;

namespace {

void pumpUntil(const std::function<bool()>& done, int timeoutMs = 10000) {
  QElapsedTimer t;
  t.start();
  while (!done()) {
    if (t.elapsed() > timeoutMs) {
      std::fprintf(stderr, "FAIL: pumpUntil timed out after %d ms\n", timeoutMs);
      std::exit(1);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
  }
}

void writeFile(const QString& path, const QByteArray& data) {
  QFile f(path);
  assert(f.open(QIODevice::WriteOnly));
  assert(f.write(data) == data.size());
  f.close();
}

QByteArray readFile(const QString& path) {
  QFile f(path);
  assert(f.open(QIODevice::ReadOnly));
  return f.readAll();
}

} // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);

  QTemporaryDir tmp;
  assert(tmp.isValid());
  const QString root = tmp.path();

  // 1. FIFO non-blocking guard in readTextPreviewSync (must return immediately, never hang!)
  const QString fifoPath = root + QStringLiteral("/pipe.txt");
  assert(::mkfifo(QFile::encodeName(fifoPath).constData(), 0600) == 0);
  QElapsedTimer fifoTimer;
  fifoTimer.start();
  const QString fifoPrev = readTextPreviewSync(fifoPath, 4096);
  assert(fifoPrev.isEmpty());
  assert(fifoTimer.elapsed() < 500);

  // Regular file preview still works
  const QString regPath = root + QStringLiteral("/hello.txt");
  writeFile(regPath, "Hello Lerp Files!");
  assert(readTextPreviewSync(regPath, 4096) == QStringLiteral("Hello Lerp Files!"));

  // 2. End-to-end FileEngine on Qt6 QEventDispatcherGlib:
  //    Create folder, Copy with atomic Replace conflict, Undo/Redo, Compress & Extract!
  int reloads = 0;
  int conflicts = 0;
  int archiveLinkPrompts = 0;
  luciole::ArchiveLinkChoice nextLinkChoice = luciole::ArchiveLinkChoice::Skip;
  FileEngineCallbacks cb;
  cb.onReloadNeeded = [&](QString) { ++reloads; };
  cb.onConflict = [&](luciole::TransferConflict c, bool allowReplace,
                      std::function<void(luciole::TransferConflictChoice, bool)> resolve) {
    ++conflicts;
    assert(allowReplace);
    // Verify symlink-vs-dir / file-vs-file accuracy and choose Replace
    resolve(c.canMerge ? luciole::TransferConflictChoice::Merge : luciole::TransferConflictChoice::Replace, false);
  };
  cb.onArchiveLinkRequest = [&](std::shared_ptr<const luciole::ArchiveLinkRequest> req,
                                std::function<void(std::optional<luciole::ArchiveLinkChoice>)> resolve) {
    ++archiveLinkPrompts;
    assert(req && req->catalog && !req->links.empty());
    resolve(nextLinkChoice);
  };

  FileEngine engine(std::move(cb));

  // Create folder + file via engine
  engine.createFolder(root, QStringLiteral("dest"));
  pumpUntil([&] { return !engine.busy() && QDir(root + QStringLiteral("/dest")).exists(); });

  const QString destDir = root + QStringLiteral("/dest");
  const QString srcFile = root + QStringLiteral("/doc.txt");
  const QString dstFile = destDir + QStringLiteral("/doc.txt");
  writeFile(srcFile, "new-version-v2");
  writeFile(dstFile, "old-version-v1");

  // Copy over existing file -> triggers conflict dialog -> atomic RENAME_EXCHANGE replace!
  engine.startTransfer({srcFile}, destDir, false);
  pumpUntil([&] { return !engine.busy() && conflicts == 1; });
  assert(readFile(dstFile) == "new-version-v2");
  assert(readFile(srcFile) == "new-version-v2");

  // Rename + Proof-based Undo + Redo!
  engine.renameSingle(dstFile, QStringLiteral("renamed.txt"));
  const QString renamedFile = destDir + QStringLiteral("/renamed.txt");
  pumpUntil([&] { return !engine.busy() && QFile::exists(renamedFile); });
  assert(!QFile::exists(dstFile));

  engine.undo();
  pumpUntil([&] { return !engine.busy() && QFile::exists(dstFile); });
  assert(!QFile::exists(renamedFile));

  engine.redo();
  pumpUntil([&] { return !engine.busy() && QFile::exists(renamedFile); });
  assert(!QFile::exists(dstFile));

  // Compress + Extract via libarchive ArchiveService (zero shell calls!)
  const QString zipPath = root + QStringLiteral("/bundle.zip");
  const auto fmt = FileEngine::archiveFormatForName(QStringLiteral("bundle.zip"));
  assert(fmt.has_value());
  engine.compressItems({renamedFile}, zipPath, *fmt);
  pumpUntil([&] { return !engine.busy() && QFile::exists(zipPath); });

  const QString extractParent = root + QStringLiteral("/out");
  assert(QDir().mkpath(extractParent));
  engine.extractArchive(zipPath, extractParent);
  pumpUntil([&] { return !engine.busy() && QFile::exists(extractParent + QStringLiteral("/bundle/renamed.txt")); });
  assert(readFile(extractParent + QStringLiteral("/bundle/renamed.txt")) == "new-version-v2");

  // Archive symlink review gating (#544): external symlink prompts for Skip vs Restore
  {
    const QString linkSrcDir = root + QStringLiteral("/link-src");
    assert(QDir().mkpath(linkSrcDir));
    const QString normalFile = linkSrcDir + QStringLiteral("/safe.txt");
    writeFile(normalFile, "safe-payload");
    const QString escapeLink = linkSrcDir + QStringLiteral("/escape");
    assert(::symlink("../outside.txt", QFile::encodeName(escapeLink).constData()) == 0);

    const QString linkZip = root + QStringLiteral("/links.zip");
    engine.compressItems({normalFile, escapeLink}, linkZip, luciole::ArchiveFormat::Zip);
    pumpUntil([&] { return !engine.busy() && QFile::exists(linkZip); });

    // Skip external links: regular file extracts, symlink is skipped
    nextLinkChoice = luciole::ArchiveLinkChoice::Skip;
    const QString skipOut = root + QStringLiteral("/out-skip");
    assert(QDir().mkpath(skipOut));
    engine.extractArchive(linkZip, skipOut);
    pumpUntil([&] { return !engine.busy() && archiveLinkPrompts == 1; });
    assert(readFile(skipOut + QStringLiteral("/links/safe.txt")) == "safe-payload");
    struct stat skipLinkSt{};
    assert(::lstat(QFile::encodeName(skipOut + QStringLiteral("/links/escape")).constData(), &skipLinkSt) != 0);

    // Restore external links: both regular file and symlink are restored
    nextLinkChoice = luciole::ArchiveLinkChoice::Restore;
    const QString restoreOut = root + QStringLiteral("/out-restore");
    assert(QDir().mkpath(restoreOut));
    engine.extractArchive(linkZip, restoreOut);
    pumpUntil([&] { return !engine.busy() && archiveLinkPrompts == 2; });
    assert(readFile(restoreOut + QStringLiteral("/links/safe.txt")) == "safe-payload");
    struct stat restoreLinkSt{};
    assert(::lstat(QFile::encodeName(restoreOut + QStringLiteral("/links/escape")).constData(), &restoreLinkSt) == 0);
    assert(S_ISLNK(restoreLinkSt.st_mode));
  }

  // PermissionService: setExecutableBit on 0600 file must ONLY set owner +x (0700), never world +x (0711)!
  assert(::chmod(QFile::encodeName(srcFile).constData(), 0600) == 0);
  bool permDone = false;
  bool permOk = false;
  engine.setExecutableBit(srcFile, true, [&](bool ok, QString) {
    permOk = ok;
    permDone = true;
  });
  pumpUntil([&] { return permDone; });
  assert(permOk);
  struct stat st{};
  assert(::stat(QFile::encodeName(srcFile).constData(), &st) == 0);
  assert((st.st_mode & 0777) == 0700);

  // DirectorySession + FileEngine::toFileEntries on Qt6 GMainContext
  luciole::DirectorySession session;
  bool sessionReady = false;
  session.setChangedCallback([&]() {
    if (session.snapshot().status == luciole::DirectoryStatus::Ready) sessionReady = true;
  });
  session.open(FileEngine::locationFromLocalPath(root));
  pumpUntil([&] { return sessionReady; });
  const QVector<FileEntry> listed = FileEngine::toFileEntries(session.snapshot().entries, false);
  assert(listed.size() >= 3);
  session.setChangedCallback({});
  session.cancel();

  // 3. Large media directory (10,000 recordings) stress test:
  //    Verifies fast shared-folder FileEngine::toFileEntries() conversion + precomputed-key sorting
  //    (both eager and catalogue mode) plus dangling symlink safety without synchronous stat().
  {
    QTemporaryDir hugeTmp;
    assert(hugeTmp.isValid());
    const QString hugeDir = hugeTmp.path();
    const QByteArray dirEnc = QFile::encodeName(hugeDir);
    const int dirfd = ::open(dirEnc.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dirfd >= 0);
    constexpr int kHugeCount = 10000;
    for (int i = 0; i < kHugeCount; ++i) {
      char fname[64];
      std::snprintf(fname, sizeof(fname), "recording-%05d.mp4", i);
      const int fd = ::openat(dirfd, fname, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
      assert(fd >= 0);
      ::close(fd);
    }
    assert(::symlinkat("does-not-exist.mp4", dirfd, "dangling-link.mp4") == 0);
    ::close(dirfd);

    // Eager mode (Modified/Size/Type sorts)
    luciole::DirectorySession eagerSession;
    bool eagerReady = false;
    eagerSession.setChangedCallback([&]() {
      if (eagerSession.snapshot().status == luciole::DirectoryStatus::Ready) eagerReady = true;
    });
    QElapsedTimer t;
    t.start();
    eagerSession.open(FileEngine::locationFromLocalPath(hugeDir));
    pumpUntil([&] { return eagerReady; }, 10000);
    const qint64 listMs = t.elapsed();

    t.restart();
    const QVector<FileEntry> converted = FileEngine::toFileEntries(eagerSession.snapshot().entries, false);
    const qint64 convertMs = t.elapsed();
    assert(converted.size() == kHugeCount + 1);

    t.restart();
    const auto byMod = computeFilteredSortedIndices(converted, {}, EntrySortKey::Modified, false, false);
    const auto byName = computeFilteredSortedIndices(converted, {}, EntrySortKey::Name, true, false);
    const auto bySize = computeFilteredSortedIndices(converted, {}, EntrySortKey::Size, false, false);
    const auto byType = computeFilteredSortedIndices(converted, {}, EntrySortKey::Type, true, false);
    const qint64 sortMs = t.elapsed();
    assert(static_cast<int>(byMod.size()) == kHugeCount + 1);
    assert(static_cast<int>(byName.size()) == kHugeCount + 1);
    assert(static_cast<int>(bySize.size()) == kHugeCount + 1);
    assert(static_cast<int>(byType.size()) == kHugeCount + 1);
    assert(converted[byName.front()].name == QStringLiteral("dangling-link.mp4"));
    assert(converted[byName.back()].name == QStringLiteral("recording-09999.mp4"));
    // Ensure conversion + all 4 sorts on 10,000 entries stay snappy (never multi-second hang)
    assert(convertMs < 2000);
    assert(sortMs < 4000);
    eagerSession.setChangedCallback({});
    eagerSession.cancel();

    // Catalogue mode (Name sort on huge dirs)
    luciole::DirectorySession catSession;
    catSession.setCatalogueEnabled(true);
    bool catReady = false;
    catSession.setChangedCallback([&]() {
      if (catSession.snapshot().status == luciole::DirectoryStatus::Ready) catReady = true;
    });
    t.restart();
    catSession.open(FileEngine::locationFromLocalPath(hugeDir));
    pumpUntil([&] { return catReady; }, 10000);
    const qint64 catListMs = t.elapsed();
    assert(catSession.snapshot().entries.isCatalogue());
    const QVector<FileEntry> catConverted = FileEngine::toFileEntries(catSession.snapshot().entries, false);
    assert(catConverted.size() == kHugeCount + 1);
    catSession.setChangedCallback({});
    catSession.cancel();

    std::printf("huge_dir_stress (10k mp4s): eager_list=%lldms, cat_list=%lldms, convert=%lldms, 4x_sort=%lldms\n",
                static_cast<long long>(listMs), static_cast<long long>(catListMs),
                static_cast<long long>(convertMs), static_cast<long long>(sortMs));
  }

  // 4. ThumbnailScheduler deduplication, cap, and active-write cool-off checks
  {
    QObject scope;
    int refreshes = 0;
    ThumbnailScheduler sched;
    sched.init(&scope, [&]() { ++refreshes; });

    // Recently-modified file (< 3s old) must be deferred rather than queued immediately
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    sched.request(root + QStringLiteral("/active-recording.mp4"), 256, false, nowMs);
    assert(sched.pendingCount() == 0);

    // Repeated requests for the same path deduplicate to a single pending entry
    const QString oldPath = root + QStringLiteral("/settled.png");
    sched.request(oldPath, 256, false, nowMs - 10000);
    sched.request(oldPath, 256, false, nowMs - 10000);
    sched.request(oldPath, 256, false, nowMs - 10000);
    assert(sched.pendingCount() == 1);
    assert(sched.isPending(oldPath));

    // Normal requests stay bounded at kMaxPending
    for (int i = 0; i < 80; ++i) {
      sched.request(root + QStringLiteral("/item-%1.png").arg(i), 256, false, nowMs - 10000);
    }
    assert(sched.pendingCount() <= ThumbnailScheduler::kMaxPending);

    sched.reset();
    assert(sched.pendingCount() == 0);
  }

  // Multi-job activity tracking & cleanup
  const auto activities = engine.jobActivities();
  assert(!activities.empty());
  assert(engine.activeJobCount() == 0);
  engine.clearFinishedJobs();
  assert(engine.jobActivities().empty());

  engine.shutdown();
  std::printf("files_facade_test: ALL PASSED (reloads=%d, conflicts=%d, listed=%lld)\n",
              reloads, conflicts, static_cast<long long>(listed.size()));
  return 0;
}
